#include "arena/leaderboard.h"
#include "arena/match_browser.h"
#include "arena/match_replay.h"
#include "arena/match_runner.h"
#include "arena/spectator.h"
#include "arena/tournament.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/ollama_backend.h"
#include "gateway/replay.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_recorder.h"

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

// replayarena CLI (issue #4 part 3b; verify/spectate/match added in
// issue #5 parts 5b and 5c).
//
//   replayarena replay <trace-file>
//     Replays a trace and reports the verdict. Exit codes per SPEC 4.6:
//     0 clean, 1 divergence, 2 corruption (including unreadable files).
//
//   replayarena verify <trace-file>
//     Verifies a recorded werewolf match: gateway replay must be clean
//     and the match must reconstruct from the recorded requests and
//     replies alone (prompt bytes re-derived and compared). Prints the
//     transcript hash. Same exit codes as replay.
//
//   replayarena spectate <trace-file> [--omniscient]
//     Renders a recorded match for a human viewer. The default view is
//     what a village onlooker would see (wolf votes, seer inspections,
//     and living players' roles hidden); --omniscient shows the full
//     transcript. Verification runs first - a trace that does not verify
//     is not rendered. Same exit codes as verify.
//
//   replayarena match <trace-file> [--players N] [--seed S]
//                     [--discussion-rounds R] [--max-attempts K]
//                     [--model NAME] [--ollama HOST:PORT] [--omniscient]
//     Runs one werewolf match through the gateway, records it to
//     trace-file, and renders it. The backend is the deterministic mock
//     unless --ollama is given (which requires --model). Exit 0 iff the
//     match completed and the trace was written.
//
//   replayarena tournament <out-dir> [flags]
//     Runs N matches from one tournament seed (issue #36): per-match
//     master seeds and seat rosters are derived sub-seeds, so the whole
//     tournament is reproducible from one number. Writes match-<i>.trace
//     per match plus index.txt. Exit 0 iff every match completed.
//
//   replayarena leaderboard <dir>
//     Aggregates every .trace in the directory (issue #36): traces are
//     verified first, and ONLY verified traces with seat rosters count;
//     the rest are excluded and reported by name with a reason. Prints
//     the per-model table (seat-level per-role tallies, no blended
//     rating) and writes <dir>/leaderboard.json. Exit 0 iff at least
//     one match counted.
//
//   replayarena serve <dir> [--port P]
//     The match browser (issue #37): a read-only web view over the
//     directory's traces on 127.0.0.1 (default port 8080). Every trace
//     is verified at startup; unverified traces are listed with their
//     verdict but never rendered - the spectate rule on the web.
//
//   replayarena record-fixture <trace-file>
//     Records the canonical fixture workload (deterministic mock-backend
//     run with cancellations) to a trace file. Regenerates the committed
//     CI fixture; identical code produces identical bytes on every
//     platform, so a regenerated fixture only differs when behavior does.
namespace {

using namespace replayarena;

// Reads a whole file as binary, or nullopt (with a message on stderr)
// when it cannot be opened.
std::optional<std::string> read_binary_file(const char* command, const char* path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "%s: cannot read %s\n", command, path);
    return std::nullopt;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return std::move(buffer).str();
}

int run_replay(const char* path) {
  const std::optional<std::string> bytes = read_binary_file("replay", path);
  if (!bytes.has_value()) {
    return 2;
  }
  const ReplayResult result = replay_trace(*bytes);

  switch (result.verdict) {
  case ReplayVerdict::kClean:
    std::printf("clean: %zu records matched", result.records_matched);
    if (result.header.has_value()) {
      std::printf(" (seed=%llu git=%s)", static_cast<unsigned long long>(result.header->seed),
                  result.header->git_hash.c_str());
    }
    std::printf("\n");
    return 0;
  case ReplayVerdict::kDivergence: {
    const ReplayDivergence& d = *result.divergence;
    std::printf("DIVERGENCE at record %zu (tick %llu, component %s)\n", d.record_index,
                static_cast<unsigned long long>(d.tick), d.component.c_str());
    std::printf("  expected: %s\n            sha256=%s\n", d.expected.c_str(),
                d.expected_sha256.c_str());
    std::printf("  actual:   %s\n            sha256=%s\n", d.actual.c_str(),
                d.actual_sha256.c_str());
    std::printf("  last %zu matched records:\n", d.context.size());
    for (const std::string& line : d.context) {
      std::printf("    %s\n", line.c_str());
    }
    return 1;
  }
  case ReplayVerdict::kCorrupt:
    std::fprintf(stderr, "corrupt: %s is not a readable trace\n", path);
    return 2;
  }
  return 2; // unreachable
}

int run_verify(const char* path) {
  const std::optional<std::string> bytes = read_binary_file("verify", path);
  if (!bytes.has_value()) {
    return 2;
  }
  const arena::MatchReplayResult result = arena::replay_match(*bytes);

  switch (result.verdict) {
  case arena::MatchReplayVerdict::kClean: {
    const arena::MatchMeta& meta = *result.meta;
    std::printf("verified: match reconstructs cleanly from the trace\n");
    std::printf("  seed=%llu players=%zu discussion_rounds=%zu max_attempts=%zu\n",
                static_cast<unsigned long long>(result.header->seed), meta.game.player_count,
                meta.game.discussion_rounds, meta.max_attempts);
    if (!meta.seat_models.empty()) {
      std::string models;
      for (std::size_t i = 0; i < meta.seat_models.size(); ++i) {
        models += (i == 0 ? "" : ",") + meta.seat_models[i];
      }
      std::printf("  models=%s\n", models.c_str());
    }
    std::printf("  winner=%s rounds=%zu events=%zu\n",
                result.winner == arena::Team::kVillage ? "village" : "werewolves", result.rounds,
                result.transcript.size());
    std::printf("  requests=%zu retries=%zu fallbacks=%zu\n", result.stats.requests_submitted,
                result.stats.retries, result.stats.fallbacks);
    std::printf("transcript sha256=%s\n", result.transcript_hash.c_str());
    return 0;
  }
  case arena::MatchReplayVerdict::kDivergence:
    std::printf("DIVERGENCE: %s\n", result.detail.c_str());
    if (result.gateway_divergence.has_value()) {
      const ReplayDivergence& d = *result.gateway_divergence;
      std::printf("  at record %zu (tick %llu, component %s)\n", d.record_index,
                  static_cast<unsigned long long>(d.tick), d.component.c_str());
      std::printf("  expected: %s\n            sha256=%s\n", d.expected.c_str(),
                  d.expected_sha256.c_str());
      std::printf("  actual:   %s\n            sha256=%s\n", d.actual.c_str(),
                  d.actual_sha256.c_str());
    }
    return 1;
  case arena::MatchReplayVerdict::kCorrupt:
    std::fprintf(stderr, "corrupt: %s: %s\n", path, result.detail.c_str());
    return 2;
  }
  return 2; // unreachable
}

int run_spectate(const char* path, bool omniscient) {
  const std::optional<std::string> bytes = read_binary_file("spectate", path);
  if (!bytes.has_value()) {
    return 2;
  }
  const arena::MatchReplayResult result = arena::replay_match(*bytes);
  if (result.verdict == arena::MatchReplayVerdict::kDivergence) {
    std::printf("DIVERGENCE: %s\n", result.detail.c_str());
    std::printf("(a trace that does not verify is not rendered; run verify for the full report)\n");
    return 1;
  }
  if (result.verdict == arena::MatchReplayVerdict::kCorrupt) {
    std::fprintf(stderr, "corrupt: %s: %s\n", path, result.detail.c_str());
    return 2;
  }
  std::fputs(arena::render_transcript(result.transcript, omniscient).c_str(), stdout);
  return 0;
}

// --- the match command -------------------------------------------------

struct MatchCliOptions {
  const char* trace_path = nullptr;
  std::size_t players = 7;
  std::uint64_t seed = 1;
  std::size_t discussion_rounds = 1;
  std::size_t max_attempts = 3;
  std::string model = "mock";
  std::optional<std::string> ollama_host;
  int ollama_port = 0;
  bool omniscient = false;
};

bool parse_u64_arg(const char* text, std::uint64_t& out) {
  const std::string_view view(text);
  const auto [ptr, ec] = std::from_chars(view.data(), view.data() + view.size(), out);
  return ec == std::errc() && ptr == view.data() + view.size();
}

// "HOST:PORT" -> (host, port); false on any other shape.
bool parse_host_port(const char* text, std::string& host, int& port) {
  const std::string_view view(text);
  const std::size_t colon = view.rfind(':');
  if (colon == std::string_view::npos || colon == 0 || colon + 1 == view.size()) {
    return false;
  }
  std::uint64_t value = 0;
  if (!parse_u64_arg(std::string(view.substr(colon + 1)).c_str(), value) || value == 0 ||
      value > 65535) {
    return false;
  }
  host = std::string(view.substr(0, colon));
  port = static_cast<int>(value);
  return true;
}

// Parses `match <trace-file> [flags]`; false (with a stderr message) on
// any malformed input. No silent defaults for malformed values.
bool parse_match_options(int argc, char** argv, MatchCliOptions& options) {
  if (argc < 3 || std::string_view(argv[2]).substr(0, 2) == "--") {
    std::fprintf(stderr, "match: first argument must be the output trace file\n");
    return false;
  }
  options.trace_path = argv[2];
  for (int i = 3; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--omniscient") {
      options.omniscient = true;
      continue;
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "match: %s needs a value\n", argv[i]);
      return false;
    }
    const char* value = argv[++i];
    std::uint64_t number = 0;
    if (flag == "--players" && parse_u64_arg(value, number) && number > 0) {
      options.players = static_cast<std::size_t>(number);
    } else if (flag == "--seed" && parse_u64_arg(value, number)) {
      options.seed = number;
    } else if (flag == "--discussion-rounds" && parse_u64_arg(value, number)) {
      options.discussion_rounds = static_cast<std::size_t>(number);
    } else if (flag == "--max-attempts" && parse_u64_arg(value, number) && number > 0) {
      options.max_attempts = static_cast<std::size_t>(number);
    } else if (flag == "--model") {
      options.model = value;
    } else if (flag == "--ollama") {
      std::string host;
      int port = 0;
      if (!parse_host_port(value, host, port)) {
        std::fprintf(stderr, "match: --ollama expects HOST:PORT, got %s\n", value);
        return false;
      }
      options.ollama_host = std::move(host);
      options.ollama_port = port;
    } else {
      std::fprintf(stderr, "match: unknown or malformed option %s %s\n", argv[i - 1], value);
      return false;
    }
  }
  if (options.ollama_host.has_value() && options.model == "mock") {
    std::fprintf(stderr, "match: --ollama requires --model (the Ollama model name)\n");
    return false;
  }
  return true;
}

int run_match_cmd(const MatchCliOptions& options) {
  arena::MatchConfig config;
  config.game = arena::GameConfig{options.players, options.discussion_rounds};
  config.master_seed = options.seed;
  config.model = options.model;
  config.fallback.max_attempts = options.max_attempts;
  config.query_timeout = std::chrono::seconds(120);
  config.gateway.worker_count = 4;

  std::ofstream out(options.trace_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::fprintf(stderr, "match: cannot write %s\n", options.trace_path);
    return 2;
  }
  TraceRecorder recorder(out, arena::match_trace_header(config, "cli"));

  // The mock is seeded from the master seed so different seeds give
  // different (still deterministic) games; the Ollama backend gets the
  // seed and temperature 0 for as much backend determinism as the model
  // server offers - replay never depends on it (SPEC section 6).
  std::unique_ptr<Backend> backend;
  if (options.ollama_host.has_value()) {
    OllamaBackend::Options ollama;
    ollama.host = *options.ollama_host;
    ollama.port = options.ollama_port;
    ollama.seed = options.seed;
    ollama.temperature = 0.0;
    backend = std::make_unique<OllamaBackend>(std::move(ollama));
  } else {
    backend = std::make_unique<MockBackend>(options.seed);
  }

  SteadyClock clock;
  const arena::MatchResult result = arena::run_match(config, clock, *backend, &recorder);
  if (!result.completed) {
    std::fprintf(stderr, "match: did not complete (player count must be >= 5)\n");
    return 1;
  }
  out.flush();
  if (!recorder.ok() || !out) {
    std::fprintf(stderr, "match: write to %s failed\n", options.trace_path);
    return 2;
  }

  std::fputs(arena::render_transcript(result.transcript, options.omniscient).c_str(), stdout);
  std::printf("\nrecorded: %s (seed=%llu players=%zu)\n", options.trace_path,
              static_cast<unsigned long long>(options.seed), options.players);
  std::printf("  requests=%zu retries=%zu fallbacks=%zu\n", result.stats.requests_submitted,
              result.stats.retries, result.stats.fallbacks);
  std::printf("transcript sha256=%s\n", arena::transcript_sha256(result.transcript).c_str());
  std::printf("verify with: replayarena verify %s\n", options.trace_path);
  return 0;
}

// --- the tournament command --------------------------------------------

struct TournamentCliOptions {
  const char* out_dir = nullptr;
  arena::TournamentConfig config;
  std::optional<std::string> ollama_host;
  int ollama_port = 0;
};

std::vector<std::string> split_csv(std::string_view text) {
  std::vector<std::string> out;
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    out.emplace_back(text.substr(0, comma));
    if (comma == std::string_view::npos) {
      break;
    }
    text.remove_prefix(comma + 1);
  }
  return out;
}

// Parses `tournament <out-dir> [flags]`; false (with a stderr message)
// on malformed input - no silent defaults for malformed values.
bool parse_tournament_options(int argc, char** argv, TournamentCliOptions& options) {
  if (argc < 3 || std::string_view(argv[2]).substr(0, 2) == "--") {
    std::fprintf(stderr, "tournament: first argument must be the output directory\n");
    return false;
  }
  options.out_dir = argv[2];
  options.config.models = {"mock"};
  options.config.match_count = 1;
  options.config.seed = 1;
  options.config.game.player_count = 7;
  options.config.query_timeout = std::chrono::seconds(120);
  options.config.gateway.worker_count = 4;
  options.config.git_hash = "cli";
  for (int i = 3; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (i + 1 >= argc) {
      std::fprintf(stderr, "tournament: %s needs a value\n", argv[i]);
      return false;
    }
    const char* value = argv[++i];
    std::uint64_t number = 0;
    if (flag == "--models") {
      options.config.models = split_csv(value);
    } else if (flag == "--matches" && parse_u64_arg(value, number) && number > 0) {
      options.config.match_count = static_cast<std::size_t>(number);
    } else if (flag == "--seed" && parse_u64_arg(value, number)) {
      options.config.seed = number;
    } else if (flag == "--players" && parse_u64_arg(value, number) && number > 0) {
      options.config.game.player_count = static_cast<std::size_t>(number);
    } else if (flag == "--discussion-rounds" && parse_u64_arg(value, number)) {
      options.config.game.discussion_rounds = static_cast<std::size_t>(number);
    } else if (flag == "--max-attempts" && parse_u64_arg(value, number) && number > 0) {
      options.config.fallback.max_attempts = static_cast<std::size_t>(number);
    } else if (flag == "--ollama") {
      std::string host;
      int port = 0;
      if (!parse_host_port(value, host, port)) {
        std::fprintf(stderr, "tournament: --ollama expects HOST:PORT, got %s\n", value);
        return false;
      }
      options.ollama_host = std::move(host);
      options.ollama_port = port;
    } else {
      std::fprintf(stderr, "tournament: unknown or malformed option %s %s\n", argv[i - 1], value);
      return false;
    }
  }
  if (!arena::tournament_config_valid(options.config)) {
    std::fprintf(stderr, "tournament: --models must be non-empty names, --matches >= 1\n");
    return false;
  }
  if (options.ollama_host.has_value() &&
      options.config.models == std::vector<std::string>{"mock"}) {
    std::fprintf(stderr, "tournament: --ollama requires --models (Ollama model names)\n");
    return false;
  }
  return true;
}

int run_tournament_cmd(const TournamentCliOptions& options) {
  std::error_code ec;
  std::filesystem::create_directories(options.out_dir, ec);
  if (ec) {
    std::fprintf(stderr, "tournament: cannot create %s: %s\n", options.out_dir,
                 ec.message().c_str());
    return 2;
  }

  std::unique_ptr<Backend> backend;
  if (options.ollama_host.has_value()) {
    OllamaBackend::Options ollama;
    ollama.host = *options.ollama_host;
    ollama.port = options.ollama_port;
    ollama.seed = options.config.seed;
    ollama.temperature = 0.0;
    backend = std::make_unique<OllamaBackend>(std::move(ollama));
  } else {
    // The mock keys output on (seed, model, prompt), so distinct model
    // labels behave as distinct deterministic "models" - useful for
    // exercising mixed-seat tournaments without a model server.
    backend = std::make_unique<MockBackend>(options.config.seed);
  }

  SteadyClock clock;
  std::vector<arena::TournamentMatchResult> results;
  bool all_completed = true;
  for (std::size_t i = 0; i < options.config.match_count; ++i) {
    const std::filesystem::path trace_path =
        std::filesystem::path(options.out_dir) / ("match-" + std::to_string(i) + ".trace");
    std::ofstream out(trace_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      std::fprintf(stderr, "tournament: cannot write %s\n", trace_path.string().c_str());
      return 2;
    }
    arena::TournamentMatchResult result =
        arena::run_tournament_match(options.config, i, clock, *backend, out);
    out.flush();
    if (!result.result.completed || !out) {
      std::fprintf(stderr, "tournament: match %zu failed\n", i);
      all_completed = false;
    } else {
      std::printf("%s winner=%s rounds=%zu fallbacks=%zu sha256=%s\n", result.trace_name.c_str(),
                  result.result.winner == arena::Team::kVillage ? "village" : "werewolves",
                  result.result.rounds, result.result.stats.fallbacks,
                  result.transcript_hash.c_str());
    }
    results.push_back(std::move(result));
  }

  const std::filesystem::path index_path = std::filesystem::path(options.out_dir) / "index.txt";
  std::ofstream index(index_path, std::ios::binary | std::ios::trunc);
  index << arena::render_tournament_index(options.config, results);
  index.flush();
  if (!index) {
    std::fprintf(stderr, "tournament: cannot write %s\n", index_path.string().c_str());
    return 2;
  }
  std::printf("recorded %zu matches + index in %s\n", results.size(), options.out_dir);
  return all_completed ? 0 : 1;
}

// Reads every .trace in dir as (file name, bytes), sorted by name so
// OS directory iteration order cannot leak into any output.
bool read_trace_directory(const char* command, const char* dir,
                          std::vector<std::pair<std::string, std::string>>& traces) {
  std::error_code ec;
  std::vector<std::filesystem::path> trace_paths;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().extension() == ".trace") {
      trace_paths.push_back(entry.path());
    }
  }
  if (ec) {
    std::fprintf(stderr, "%s: cannot read %s: %s\n", command, dir, ec.message().c_str());
    return false;
  }
  std::sort(trace_paths.begin(), trace_paths.end());
  for (const std::filesystem::path& path : trace_paths) {
    std::optional<std::string> bytes = read_binary_file(command, path.string().c_str());
    if (!bytes.has_value()) {
      return false;
    }
    traces.emplace_back(path.filename().string(), *std::move(bytes));
  }
  return true;
}

int run_leaderboard(const char* dir) {
  std::vector<std::pair<std::string, std::string>> traces;
  if (!read_trace_directory("leaderboard", dir, traces)) {
    return 2;
  }
  const arena::Leaderboard board = arena::build_leaderboard(traces);
  std::fputs(arena::render_leaderboard_text(board).c_str(), stdout);

  const std::filesystem::path json_path = std::filesystem::path(dir) / "leaderboard.json";
  std::ofstream json(json_path, std::ios::binary | std::ios::trunc);
  json << arena::render_leaderboard_json(board);
  json.flush();
  if (!json) {
    std::fprintf(stderr, "leaderboard: cannot write %s\n", json_path.string().c_str());
    return 2;
  }
  std::printf("wrote %s\n", json_path.string().c_str());
  return board.matches_counted > 0 ? 0 : 1;
}

int run_serve(const char* dir, int port) {
  std::vector<std::pair<std::string, std::string>> traces;
  if (!read_trace_directory("serve", dir, traces)) {
    return 2;
  }
  arena::MatchBrowser browser(traces);
  std::printf("verified %zu of %zu traces in %s\n", browser.verified_count(), traces.size(), dir);
  // Loopback on purpose: the browser is read-only but unauthenticated
  // (SPEC section 9 non-goals); exposing it wider is a deliberate act
  // for a reverse proxy, not a default.
  std::printf("serving on http://127.0.0.1:%d (Ctrl-C to stop)\n", port);
  std::fflush(stdout); // the listen below blocks; piped output must not sit in the buffer
  if (!browser.serve_forever("127.0.0.1", port)) {
    std::fprintf(stderr, "serve: cannot bind 127.0.0.1:%d\n", port);
    return 2;
  }
  return 0;
}

// Mirrors the replay tests' recorded workload: 10 sequential requests on a
// SimulatedClock, three of them cancelled before submission so the core
// deterministically observes the cancels at arrival.
int run_record_fixture(const char* path) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::fprintf(stderr, "record-fixture: cannot write %s\n", path);
    return 2;
  }

  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Scheduler::Config config;
  config.worker_count = 2;

  TraceHeader header;
  header.seed = 20260809;
  header.git_hash = "fixture-v1"; // fixed on purpose: bytes change only when behavior does
  header.config = Scheduler::effective_core_config(config);
  TraceRecorder recorder(out, header);

  std::mutex mutex;
  std::condition_variable delivered_cv;
  std::size_t delivered = 0;
  {
    Scheduler scheduler(
        config, clock, backend, sink,
        [&](RequestOutcome) {
          std::lock_guard<std::mutex> lock(mutex);
          ++delivered;
          delivered_cv.notify_all();
        },
        nullptr, &recorder);
    for (std::uint64_t id = 1; id <= 10; ++id) {
      Request request;
      request.id = id;
      request.client_id = "fixture-client";
      request.model = "fixture-model";
      request.prompt = "fixture-prompt-" + std::to_string(id);
      request.deadline = clock.now() + std::chrono::hours(1);
      if (id == 2 || id == 5 || id == 8) {
        request.cancel_token = std::make_shared<CancelToken>();
        request.cancel_token->cancel();
      }
      if (scheduler.submit(std::move(request)) != SubmitResult::kAccepted) {
        std::fprintf(stderr, "record-fixture: submission %llu refused\n",
                     static_cast<unsigned long long>(id));
        return 2;
      }
      std::unique_lock<std::mutex> lock(mutex);
      delivered_cv.wait(lock, [&] { return delivered >= id; });
    }
  } // destructor shuts down; the shutdown input lands in the trace

  if (!recorder.ok() || !out) {
    std::fprintf(stderr, "record-fixture: write to %s failed\n", path);
    return 2;
  }
  out.close();
  std::printf("recorded fixture: %s\n", path);
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string(argv[1]) == "replay") {
    return run_replay(argv[2]);
  }
  if (argc == 3 && std::string(argv[1]) == "verify") {
    return run_verify(argv[2]);
  }
  if ((argc == 3 || argc == 4) && std::string(argv[1]) == "spectate") {
    const bool omniscient = argc == 4 && std::string(argv[3]) == "--omniscient";
    if (argc == 4 && !omniscient) {
      std::fprintf(stderr, "spectate: unknown option %s\n", argv[3]);
      return 64;
    }
    return run_spectate(argv[2], omniscient);
  }
  if (argc >= 2 && std::string(argv[1]) == "match") {
    MatchCliOptions options;
    if (!parse_match_options(argc, argv, options)) {
      return 64;
    }
    return run_match_cmd(options);
  }
  if (argc >= 2 && std::string(argv[1]) == "tournament") {
    TournamentCliOptions options;
    if (!parse_tournament_options(argc, argv, options)) {
      return 64;
    }
    return run_tournament_cmd(options);
  }
  if (argc == 3 && std::string(argv[1]) == "leaderboard") {
    return run_leaderboard(argv[2]);
  }
  if ((argc == 3 || argc == 5) && std::string(argv[1]) == "serve") {
    int port = 8080;
    std::uint64_t number = 0;
    if (argc == 5 && (std::string(argv[3]) != "--port" || !parse_u64_arg(argv[4], number) ||
                      number == 0 || number > 65535)) {
      std::fprintf(stderr, "serve: only --port <1-65535> is accepted\n");
      return 64;
    }
    if (argc == 5) {
      port = static_cast<int>(number);
    }
    return run_serve(argv[2], port);
  }
  if (argc == 3 && std::string(argv[1]) == "record-fixture") {
    return run_record_fixture(argv[2]);
  }
  std::fprintf(stderr,
               "usage: replayarena replay <trace-file>\n"
               "       replayarena verify <trace-file>\n"
               "       replayarena spectate <trace-file> [--omniscient]\n"
               "       replayarena match <trace-file> [--players N] [--seed S]\n"
               "                         [--discussion-rounds R] [--max-attempts K]\n"
               "                         [--model NAME] [--ollama HOST:PORT] [--omniscient]\n"
               "       replayarena tournament <out-dir> [--models A,B,...] [--matches N]\n"
               "                         [--seed S] [--players P] [--discussion-rounds R]\n"
               "                         [--max-attempts K] [--ollama HOST:PORT]\n"
               "       replayarena leaderboard <dir>\n"
               "       replayarena serve <dir> [--port P]\n"
               "       replayarena record-fixture <trace-file>\n");
  return 64;
}
