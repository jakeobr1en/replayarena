#include "arena/browser_pages.h"
#include "arena/match_browser.h"
#include "arena/spectator.h"
#include "arena/tournament.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/request.h"

#include <cstddef>
#include <functional>
#include <gtest/gtest.h>
#include <httplib.h>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Match browser loopback tests (issue #37, SPEC 5.2): real sockets on
// an OS-assigned port (the metrics-endpoint pattern), a directory-shaped
// input holding verified matches plus one deliberately corrupt trace.
namespace replayarena::arena {
namespace {

class ScriptedBackend final : public Backend {
 public:
  using ReplyFn = std::function<std::string(const Request&)>;
  explicit ScriptedBackend(ReplyFn fn) : fn_(std::move(fn)) {}

  [[nodiscard]] std::vector<BackendResponse> execute(const Batch& batch) override {
    std::vector<BackendResponse> out;
    out.reserve(batch.requests.size());
    for (const Request& request : batch.requests) {
      out.push_back(BackendResponse{request.id, fn_(request)});
    }
    return out;
  }

 private:
  const ReplyFn fn_;
};

std::string cooperative_reply(const Request& request) {
  const std::string& prompt = request.prompt;
  if (prompt.find("Reply with only the statement text.") != std::string::npos) {
    // Injection-shaped on purpose: this lands in web pages.
    return "<script>alert('pwn')</script> I accuse no one.";
  }
  const std::string marker = "Legal choices: ";
  const std::size_t start = prompt.find(marker) + marker.size();
  return prompt.substr(start, prompt.find_first_of(",.", start) - start);
}

// Two verified tournament matches plus one corrupt trace.
std::vector<std::pair<std::string, std::string>> browser_traces() {
  TournamentConfig config;
  config.models = {"alpha", "beta"};
  config.match_count = 2;
  config.seed = 20260810;
  config.game = GameConfig{6, 1};
  config.gateway.worker_count = 2;

  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  std::vector<std::pair<std::string, std::string>> traces;
  for (std::size_t i = 0; i < 2; ++i) {
    std::ostringstream out;
    const TournamentMatchResult result = run_tournament_match(config, i, clock, backend, out);
    EXPECT_TRUE(result.result.completed);
    traces.emplace_back(result.trace_name, std::move(out).str());
  }
  traces.emplace_back("broken.trace", traces[0].second.substr(0, 120));
  return traces;
}

class MatchBrowserTest : public ::testing::Test {
 protected:
  void SetUp() override {
    browser_ = std::make_unique<MatchBrowser>(browser_traces());
    port_ = browser_->start("127.0.0.1");
    ASSERT_GT(port_, 0);
  }

  [[nodiscard]] httplib::Result get(const std::string& path) {
    httplib::Client client("127.0.0.1", port_);
    return client.Get(path);
  }

  std::unique_ptr<MatchBrowser> browser_;
  int port_ = 0;
};

TEST_F(MatchBrowserTest, LeaderboardPageServesAggregation) {
  const httplib::Result result = get("/");
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status, 200);
  EXPECT_NE(result->body.find("2 verified matches"), std::string::npos);
  EXPECT_NE(result->body.find("alpha"), std::string::npos);
  EXPECT_NE(result->body.find("broken.trace"), std::string::npos); // excluded, named
}

TEST_F(MatchBrowserTest, MatchesPageFlagsUnverifiedAndLinksVerified) {
  const httplib::Result result = get("/matches");
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status, 200);
  EXPECT_NE(result->body.find("<a href=\"/match/match-0.trace\">"), std::string::npos);
  EXPECT_EQ(result->body.find("<a href=\"/match/broken.trace\">"), std::string::npos);
  EXPECT_NE(result->body.find("class=\"bad\">corrupt"), std::string::npos);
}

// The served page IS the pure rendering - CLI/web agreement asserted as
// byte equality against the same reconstruction the CLI would do.
TEST_F(MatchBrowserTest, MatchPageEqualsPureRenderingInBothViews) {
  const auto traces = browser_traces();
  const MatchReplayResult replayed = replay_match(traces[0].second);
  ASSERT_EQ(replayed.verdict, MatchReplayVerdict::kClean);
  BrowserMatch summary;
  summary.trace_name = "match-0.trace";
  summary.verified = true;
  summary.transcript_hash = replayed.transcript_hash;

  const httplib::Result plain = get("/match/match-0.trace");
  ASSERT_TRUE(plain);
  EXPECT_EQ(plain->status, 200);
  EXPECT_EQ(plain->body, render_match_page(summary, replayed.transcript, false));

  const httplib::Result omniscient = get("/match/match-0.trace?view=omniscient");
  ASSERT_TRUE(omniscient);
  EXPECT_EQ(omniscient->body, render_match_page(summary, replayed.transcript, true));
  EXPECT_NE(omniscient->body.find("votes to kill"), std::string::npos);
  EXPECT_EQ(plain->body.find("votes to kill"), std::string::npos);
}

TEST_F(MatchBrowserTest, InjectionShapedStatementsServeInert) {
  const httplib::Result result = get("/match/match-0.trace");
  ASSERT_TRUE(result);
  EXPECT_EQ(result->body.find("<script>alert"), std::string::npos);
  EXPECT_NE(result->body.find("&lt;script&gt;alert"), std::string::npos);
}

TEST_F(MatchBrowserTest, UnverifiedAndUnknownTracesAre404) {
  const httplib::Result broken = get("/match/broken.trace");
  ASSERT_TRUE(broken);
  EXPECT_EQ(broken->status, 404);
  const httplib::Result missing = get("/match/no-such.trace");
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status, 404);
  const httplib::Result nowhere = get("/nowhere");
  ASSERT_TRUE(nowhere);
  EXPECT_EQ(nowhere->status, 404);
}

// TSan target: concurrent readers across every route. Handlers share
// only const data built in the constructor, so this must be silent.
TEST_F(MatchBrowserTest, ConcurrentRequestsAcrossRoutesAreClean) {
  const std::vector<std::string> paths = {"/", "/matches", "/match/match-0.trace",
                                          "/match/match-1.trace?view=omniscient"};
  std::vector<std::thread> readers;
  readers.reserve(4);
  for (std::size_t t = 0; t < 4; ++t) {
    readers.emplace_back([this, &paths, t] {
      for (std::size_t i = 0; i < 8; ++i) {
        httplib::Client client("127.0.0.1", port_);
        const httplib::Result result = client.Get(paths[(t + i) % paths.size()]);
        EXPECT_TRUE(result);
        EXPECT_EQ(result->status, 200);
      }
    });
  }
  for (std::thread& reader : readers) {
    reader.join();
  }
}

} // namespace
} // namespace replayarena::arena
