#include "gateway/clock.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// Trace format tests (issue #4 part 1). The format is a contract: replay,
// divergence reporting, and the CI fixture all stand on write -> read
// giving back exactly what was written, and on corruption being a distinct
// verdict from mismatch.
namespace replayarena {
namespace {

using namespace std::chrono_literals;

TraceHeader test_header() {
  TraceHeader header;
  header.seed = 0xDEADBEEFCAFEF00D;
  header.git_hash = "0123abcd";
  header.config.max_batch_size = 8;
  header.config.max_inflight_batches = 2;
  header.config.max_wait = 5ms;
  header.config.estimated_batch_latency = 2ms;
  header.config.slack_margin = 500us;
  header.config.max_pending = 64;
  return header;
}

std::vector<TraceRecord> test_records() {
  const Clock::TimePoint t0 = Clock::TimePoint{} + 1h;
  std::vector<TraceRecord> records;
  records.emplace_back(
      TraceArrival{7, "client-a", "model-m", "prompt with\nnewline", t0 + 30s, t0});
  records.emplace_back(TraceEvent{{1, RequestEnqueued{7, "client-a"}}});
  records.emplace_back(TraceEvent{{2, BatchFormed{1, {7, 9, 11}}}});
  records.emplace_back(TraceEvent{{3, BatchDispatched{1}}});
  records.emplace_back(
      TraceCompletion{1, {{7, std::string("out\0bytes", 9)}, {9, "plain"}}, t0 + 4ms});
  records.emplace_back(TraceEvent{{4, BatchCompleted{1}}});
  records.emplace_back(TraceEvent{{5, RequestCompleted{7}}});
  records.emplace_back(TraceOutcome{{7, OutcomeStatus::kOk, "out", std::nullopt}});
  records.emplace_back(TraceTimeInput{t0 + 5ms});
  records.emplace_back(TraceEvent{{6, RequestRejected{9, RejectReason::kDeadlineInfeasible}}});
  records.emplace_back(
      TraceOutcome{{9, OutcomeStatus::kRejected, "", RejectReason::kDeadlineInfeasible}});
  records.emplace_back(TraceEvent{{7, RequestCancelled{11}}});
  records.emplace_back(TraceShutdownInput{});
  records.emplace_back(TraceAnnotation{"note-key", std::string("opaque\0value", 12)});
  return records;
}

std::string write_trace(const TraceHeader& header, const std::vector<TraceRecord>& records) {
  std::ostringstream out;
  TraceWriter writer(out, header);
  for (const TraceRecord& record : records) {
    EXPECT_TRUE(writer.write(record));
  }
  return std::move(out).str();
}

TEST(Trace, RoundTripsEveryRecordKindByteExactly) {
  const TraceHeader header = test_header();
  const std::vector<TraceRecord> records = test_records();

  TraceReader reader(write_trace(header, records));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  ASSERT_TRUE(reader.header().has_value());
  EXPECT_EQ(*reader.header(), header);

  std::vector<TraceRecord> read_back;
  for (;;) {
    TraceReadResult result = reader.next();
    if (result.status == TraceReadStatus::kEndOfTrace) {
      break;
    }
    ASSERT_EQ(result.status, TraceReadStatus::kOk);
    read_back.push_back(std::move(*result.record));
  }
  EXPECT_EQ(read_back, records);
}

TEST(Trace, IdenticalHistoriesProduceIdenticalBytes) {
  const std::string first = write_trace(test_header(), test_records());
  const std::string second = write_trace(test_header(), test_records());
  EXPECT_EQ(first, second);
}

TEST(Trace, EmptyTraceIsHeaderOnlyAndEndsCleanly) {
  TraceReader reader(write_trace(test_header(), {}));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kEndOfTrace);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kEndOfTrace); // stable
}

TEST(Trace, ArrivalReconstructsTheRequestForReplay) {
  const Clock::TimePoint t0 = Clock::TimePoint{} + 1h;
  const TraceArrival arrival{7, "c", "m", "p", t0 + 30s, t0};
  const Request request = arrival.to_request();
  EXPECT_EQ(request.id, 7u);
  EXPECT_EQ(request.client_id, "c");
  EXPECT_EQ(request.model, "m");
  EXPECT_EQ(request.prompt, "p");
  EXPECT_EQ(request.deadline, t0 + 30s);
  EXPECT_EQ(request.cancel_token, nullptr);
}

TEST(Trace, BadMagicIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  data[0] = 'X';
  EXPECT_EQ(TraceReader(data).status(), TraceReadStatus::kCorrupt);
}

TEST(Trace, TruncatedMagicIsCorrupt) {
  const std::string data = write_trace(test_header(), {});
  EXPECT_EQ(TraceReader(data.substr(0, 4)).status(), TraceReadStatus::kCorrupt);
}

TEST(Trace, MissingHeaderIsCorrupt) {
  EXPECT_EQ(TraceReader(std::string(kTraceMagic)).status(), TraceReadStatus::kCorrupt);
}

TEST(Trace, UnsupportedVersionIsCorrupt) {
  TraceHeader header = test_header();
  header.version = kTraceFormatVersion + 1;
  EXPECT_EQ(TraceReader(write_trace(header, {})).status(), TraceReadStatus::kCorrupt);
}

// Where each frame ends, byte offsets into the full trace. A cut at one of
// these is indistinguishable from a shorter valid trace - that is a
// property of any length-framed append-only format, accepted on purpose
// (see trace_file.h); semantic completeness is the replay harness's check.
std::vector<std::size_t> frame_boundaries(const std::string& data) {
  std::vector<std::size_t> cuts;
  std::size_t pos = kTraceMagic.size();
  while (pos < data.size()) {
    ByteReader head(std::string_view(data).substr(pos));
    head.u8();
    const std::uint64_t size = head.u64();
    EXPECT_FALSE(head.failed());
    pos += 1 + 8 + size;
    cuts.push_back(pos);
  }
  return cuts;
}

TEST(Trace, TruncationAtEveryByteIsCorruptOrACleanShorterTrace) {
  const std::string data = write_trace(test_header(), test_records());
  const std::vector<std::size_t> boundaries = frame_boundaries(data);
  for (std::size_t cut = 0; cut < data.size(); ++cut) {
    const bool at_boundary =
        std::find(boundaries.begin(), boundaries.end(), cut) != boundaries.end();
    TraceReader reader(data.substr(0, cut));
    if (reader.status() != TraceReadStatus::kOk) {
      ASSERT_FALSE(at_boundary && cut > kTraceMagic.size())
          << "cut at frame boundary " << cut << " should have parsed";
      continue; // header itself truncated: corrupt at construction, correct
    }
    for (;;) {
      const TraceReadResult result = reader.next();
      if (result.status == TraceReadStatus::kEndOfTrace) {
        // Only legal when the cut landed exactly on a frame boundary: the
        // prefix really is a complete, shorter trace.
        ASSERT_TRUE(at_boundary) << "mid-frame truncation (cut at " << cut
                                 << ") read as cleanly ended";
        break;
      }
      if (result.status == TraceReadStatus::kCorrupt) {
        ASSERT_FALSE(at_boundary) << "boundary truncation (cut at " << cut
                                  << ") should be a clean shorter trace";
        EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt); // sticky
        break;
      }
    }
  }
}

TEST(Trace, UnknownRecordKindIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  ByteWriter frame;
  frame.u8(200); // no such kind
  frame.u64(0);
  data += std::move(frame).take();
  TraceReader reader(std::move(data));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt);
}

TEST(Trace, SecondHeaderRecordIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  ByteWriter payload;
  encode(payload, test_header());
  const std::string bytes = std::move(payload).take();
  ByteWriter frame;
  frame.u8(static_cast<std::uint8_t>(RecordKind::kHeader));
  frame.u64(bytes.size());
  data += std::move(frame).take() + bytes;
  TraceReader reader(std::move(data));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt);
}

TEST(Trace, DeclaredSizePastEndIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  ByteWriter frame;
  frame.u8(static_cast<std::uint8_t>(RecordKind::kTimeInput));
  frame.u64(1000); // payload claims 1000 bytes; none follow
  data += std::move(frame).take();
  TraceReader reader(std::move(data));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt);
}

TEST(Trace, PayloadWithTrailingBytesIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  ByteWriter frame;
  frame.u8(static_cast<std::uint8_t>(RecordKind::kTimeInput));
  frame.u64(9); // a TraceTimeInput payload is exactly 8 bytes
  frame.i64(0);
  frame.u8(0xAB); // the lie: one trailing byte inside the declared size
  data += std::move(frame).take();
  TraceReader reader(std::move(data));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt);
}

TEST(Trace, InvalidEnumValueIsCorrupt) {
  std::string data = write_trace(test_header(), {});
  ByteWriter payload;
  payload.u64(1); // tick
  payload.u8(kEventRequestRejected);
  payload.u64(7);  // request id
  payload.u8(200); // no such RejectReason
  const std::string bytes = std::move(payload).take();
  ByteWriter frame;
  frame.u8(static_cast<std::uint8_t>(RecordKind::kEvent));
  frame.u64(bytes.size());
  data += std::move(frame).take() + bytes;
  TraceReader reader(std::move(data));
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  EXPECT_EQ(reader.next().status, TraceReadStatus::kCorrupt);
}

TEST(Trace, WriterReportsStreamFailure) {
  std::ostringstream out;
  out.setstate(std::ios::badbit);
  TraceWriter writer(out, test_header());
  EXPECT_FALSE(writer.ok());
  EXPECT_FALSE(writer.write(TraceRecord{TraceShutdownInput{}}));
}

} // namespace
} // namespace replayarena
