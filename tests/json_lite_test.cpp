#include "gateway/json_lite.h"

#include <gtest/gtest.h>
#include <optional>
#include <string>

// Tests for the minimal JSON helpers (issue #24). The extractor feeds
// backend output bytes that land in traces verbatim, so decoding is pinned
// exactly: every escape form, both surrogate boundaries, and every
// malformed-input verdict.
namespace replayarena::json {
namespace {

std::string literal(std::string_view s) {
  std::string out;
  append_string_literal(out, s);
  return out;
}

TEST(JsonAppendStringLiteral, PlainTextPassesThroughQuoted) {
  EXPECT_EQ(literal("hello"), "\"hello\"");
  EXPECT_EQ(literal(""), "\"\"");
}

TEST(JsonAppendStringLiteral, MandatoryEscapes) {
  EXPECT_EQ(literal("say \"hi\""), "\"say \\\"hi\\\"\"");
  EXPECT_EQ(literal("a\\b"), "\"a\\\\b\"");
}

TEST(JsonAppendStringLiteral, ControlCharacters) {
  EXPECT_EQ(literal("a\nb\tc\rd"), "\"a\\nb\\tc\\rd\"");
  EXPECT_EQ(literal(std::string("x\x01y", 3)), "\"x\\u0001y\"");
  EXPECT_EQ(literal(std::string("a\0b", 3)), "\"a\\u0000b\"");
}

TEST(JsonAppendStringLiteral, Utf8PassesThroughVerbatim) {
  EXPECT_EQ(literal("caf\xc3\xa9"), "\"caf\xc3\xa9\"");
}

TEST(JsonStringField, SimpleObject) {
  EXPECT_EQ(string_field(R"({"response":"hello"})", "response"), "hello");
}

TEST(JsonStringField, FieldAmongOthers) {
  const auto* body = R"({"model":"llama3","created_at":"2026-08-09T00:00:00Z",)"
                     R"("response":"the answer","done":true,"context":[1,2,3],)"
                     R"("total_duration":4935886791,"eval_count":290})";
  EXPECT_EQ(string_field(body, "response"), "the answer");
  EXPECT_EQ(string_field(body, "model"), "llama3");
}

TEST(JsonStringField, SkipsNestedValues) {
  const auto* body = R"({"a":{"x":[1,{"y":"deep"}],"z":null},"b":[[],{},"s"],"target":"found"})";
  EXPECT_EQ(string_field(body, "target"), "found");
  // The nested "y" is not a top-level field.
  EXPECT_EQ(string_field(body, "y"), std::nullopt);
}

TEST(JsonStringField, SkipsNumbersWithExponents) {
  EXPECT_EQ(string_field(R"({"n":-1.5e+10,"r":"ok"})", "r"), "ok");
}

TEST(JsonStringField, DecodesEscapes) {
  EXPECT_EQ(string_field(R"({"r":"line1\nline2 \"q\" tab\there"})", "r"),
            "line1\nline2 \"q\" tab\there");
  EXPECT_EQ(string_field(R"({"r":"a\/b\\c"})", "r"), "a/b\\c");
  EXPECT_EQ(string_field(R"({"r":"\b\f"})", "r"), "\b\f");
}

TEST(JsonStringField, DecodesUnicodeEscapes) {
  EXPECT_EQ(string_field("{\"r\":\"\\u0041\"}", "r"), "A");
  // U+00E9: two-byte UTF-8.
  EXPECT_EQ(string_field("{\"r\":\"caf\\u00e9\"}", "r"), "caf\xc3\xa9");
  // U+2603 SNOWMAN: three-byte UTF-8.
  EXPECT_EQ(string_field("{\"r\":\"\\u2603\"}", "r"), "\xe2\x98\x83");
  // U+1F600 via surrogate pair: four-byte UTF-8.
  EXPECT_EQ(string_field("{\"r\":\"\\ud83d\\ude00\"}", "r"), "\xf0\x9f\x98\x80");
  // Raw (unescaped) UTF-8 in the wire bytes passes through verbatim.
  EXPECT_EQ(string_field("{\"r\":\"caf\xc3\xa9\"}", "r"), "caf\xc3\xa9");
}

TEST(JsonStringField, RejectsLoneSurrogates) {
  EXPECT_EQ(string_field(R"({"r":"\ud83d"})", "r"), std::nullopt);
  EXPECT_EQ(string_field(R"({"r":"\ude00"})", "r"), std::nullopt);
  EXPECT_EQ(string_field(R"({"r":"\ud83dx"})", "r"), std::nullopt);
}

TEST(JsonStringField, MissingKeyIsNullopt) {
  EXPECT_EQ(string_field(R"({"a":"x"})", "b"), std::nullopt);
  EXPECT_EQ(string_field(R"({})", "a"), std::nullopt);
}

TEST(JsonStringField, NonStringValueIsNullopt) {
  EXPECT_EQ(string_field(R"({"a":42})", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":true})", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":{"b":"c"}})", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":null})", "a"), std::nullopt);
}

TEST(JsonStringField, MalformedInputIsNullopt) {
  EXPECT_EQ(string_field("", "a"), std::nullopt);
  EXPECT_EQ(string_field("not json", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"([1,2,3])", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a")", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":)", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":"unterminated)", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":"x)"
                         "\x01"
                         R"("})",
                         "a"),
            std::nullopt);
  EXPECT_EQ(string_field(R"({"a":"\q"})", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":"\u12"})", "a"), std::nullopt);
  EXPECT_EQ(string_field(R"({"a":"\u12zz"})", "a"), std::nullopt);
}

TEST(JsonStringField, ToleratesWhitespace) {
  EXPECT_EQ(string_field(" {\n\t\"a\" :\r \"x\" , \"b\" : 1 }", "a"), "x");
}

TEST(JsonStringField, RoundTripsThroughLiteral) {
  const std::string nasty =
      std::string("quote \" slash \\ nl \n nul ") + std::string("\0", 1) + " utf8 \xc3\xa9 end";
  std::string object = "{\"r\":";
  append_string_literal(object, nasty);
  object += "}";
  EXPECT_EQ(string_field(object, "r"), nasty);
}

} // namespace
} // namespace replayarena::json
