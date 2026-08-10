#pragma once

#include "gateway/trace.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace replayarena {

// Trace container framing (issue #4, SPEC.md 4.6): an 8-byte magic, one
// header record, then zero or more records, append-only.
//
// Frame: [u8 kind][u64 payload_size][payload bytes], sizes little-endian.
// The reader is strict: bad magic, unknown kind, a declared size past the
// end of the data, a payload the decoder does not consume exactly, an
// invalid enum value, a second header, or a truncated frame all surface as
// kCorrupt - corruption is a distinct verdict from divergence (SPEC 4.6
// exit codes), so it must be detected here, not misread as event mismatch.
//
// Known limit, accepted on purpose: a file cut exactly at a frame boundary
// is indistinguishable from a shorter valid trace, as in any length-framed
// append-only format. A trailer marker would fix it but break crash-tolerant
// streaming (a crashed recorder could never write it). Whether a trace is
// semantically complete - shutdown present, every accepted request carrying
// an outcome - is the replay harness's check, where it belongs.

constexpr inline std::string_view kTraceMagic = "RPLYTRC1";

// Streams records to any std::ostream (a file in production, a string
// stream in tests). Writes are append-only; ok() reports stream health.
class TraceWriter {
 public:
  TraceWriter(std::ostream& out, const TraceHeader& header) : out_(out) {
    out_.write(kTraceMagic.data(), static_cast<std::streamsize>(kTraceMagic.size()));
    ByteWriter payload;
    encode(payload, header);
    write_frame(RecordKind::kHeader, std::move(payload).take());
  }

  TraceWriter(const TraceWriter&) = delete;
  TraceWriter& operator=(const TraceWriter&) = delete;

  bool write(const TraceRecord& record) {
    ByteWriter payload;
    std::visit([&payload](const auto& r) { encode(payload, r); }, record);
    write_frame(record_kind(record), std::move(payload).take());
    return ok();
  }

  [[nodiscard]] bool ok() const { return static_cast<bool>(out_); }

 private:
  void write_frame(RecordKind kind, const std::string& payload) {
    ByteWriter frame;
    frame.u8(static_cast<std::uint8_t>(kind));
    frame.u64(payload.size());
    const std::string head = std::move(frame).take();
    out_.write(head.data(), static_cast<std::streamsize>(head.size()));
    out_.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  }

  std::ostream& out_;
};

enum class TraceReadStatus : std::uint8_t {
  kOk,
  kEndOfTrace,
  kCorrupt,
};

struct TraceReadResult {
  TraceReadStatus status = TraceReadStatus::kCorrupt;
  std::optional<TraceRecord> record; // engaged iff status == kOk
};

// Reads a complete trace held in memory. The magic and header are parsed
// at construction; header() is engaged iff status() == kOk. next() then
// yields records until kEndOfTrace. Once corrupt, always corrupt.
class TraceReader {
 public:
  explicit TraceReader(std::string data) : data_(std::move(data)) {
    if (data_.size() < kTraceMagic.size() ||
        std::string_view(data_).substr(0, kTraceMagic.size()) != kTraceMagic) {
      corrupt_ = true;
      return;
    }
    pos_ = kTraceMagic.size();
    const auto frame = next_frame();
    if (!frame.has_value() || frame->first != RecordKind::kHeader) {
      corrupt_ = true;
      return;
    }
    ByteReader payload(frame->second);
    TraceHeader header;
    if (!decode(payload, header) || !payload.at_end()) {
      corrupt_ = true;
      return;
    }
    header_ = std::move(header);
  }

  [[nodiscard]] TraceReadStatus status() const {
    return corrupt_ ? TraceReadStatus::kCorrupt : TraceReadStatus::kOk;
  }
  [[nodiscard]] const std::optional<TraceHeader>& header() const { return header_; }

  [[nodiscard]] TraceReadResult next() {
    if (corrupt_) {
      return {TraceReadStatus::kCorrupt, std::nullopt};
    }
    if (pos_ == data_.size()) {
      return {TraceReadStatus::kEndOfTrace, std::nullopt};
    }
    const auto frame = next_frame();
    if (!frame.has_value()) {
      corrupt_ = true;
      return {TraceReadStatus::kCorrupt, std::nullopt};
    }
    std::optional<TraceRecord> record = decode_record(frame->first, frame->second);
    if (!record.has_value()) {
      corrupt_ = true;
      return {TraceReadStatus::kCorrupt, std::nullopt};
    }
    return {TraceReadStatus::kOk, std::move(record)};
  }

 private:
  // Returns the next (kind, payload) frame, or nullopt on any framing
  // violation: truncated head, size past end of data.
  std::optional<std::pair<RecordKind, std::string_view>> next_frame() {
    const std::string_view rest = std::string_view(data_).substr(pos_);
    ByteReader head(rest);
    const std::uint8_t kind = head.u8();
    const std::uint64_t size = head.u64();
    constexpr std::size_t kFrameHead = 1 + 8;
    if (head.failed() || size > rest.size() - kFrameHead) {
      return std::nullopt;
    }
    const std::string_view payload = rest.substr(kFrameHead, size);
    pos_ += kFrameHead + size;
    return std::make_pair(static_cast<RecordKind>(kind), payload);
  }

  // Decodes one non-header record. The payload must be consumed exactly:
  // trailing bytes mean the declared size lied, which is corruption.
  static std::optional<TraceRecord> decode_record(RecordKind kind, std::string_view payload) {
    ByteReader reader(payload);
    std::optional<TraceRecord> out;
    switch (kind) {
    case RecordKind::kArrival: {
      TraceArrival r;
      if (decode(reader, r)) {
        out = std::move(r);
      }
      break;
    }
    case RecordKind::kCompletion: {
      TraceCompletion r;
      if (decode(reader, r)) {
        out = std::move(r);
      }
      break;
    }
    case RecordKind::kTimeInput: {
      TraceTimeInput r;
      if (decode(reader, r)) {
        out = r;
      }
      break;
    }
    case RecordKind::kShutdownInput: {
      TraceShutdownInput r;
      if (decode(reader, r)) {
        out = r;
      }
      break;
    }
    case RecordKind::kEvent: {
      TraceEvent r;
      if (decode(reader, r)) {
        out = std::move(r);
      }
      break;
    }
    case RecordKind::kOutcome: {
      TraceOutcome r;
      if (decode(reader, r)) {
        out = std::move(r);
      }
      break;
    }
    case RecordKind::kAnnotation: {
      TraceAnnotation r;
      if (decode(reader, r)) {
        out = std::move(r);
      }
      break;
    }
    case RecordKind::kHeader: // a second header is corruption
      break;
    }
    if (out.has_value() && !reader.at_end()) {
      return std::nullopt; // payload longer than the record it claims to hold
    }
    return out;
  }

  std::string data_;
  std::size_t pos_ = 0;
  bool corrupt_ = false;
  std::optional<TraceHeader> header_;
};

} // namespace replayarena
