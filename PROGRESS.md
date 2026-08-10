# PROGRESS.md - living dev log

Rules for this file:
- Update at the end of every session, no exceptions.
- Anything that cost more than 30 minutes gets written down under "Dead
  ends" in that session's entry. That pain is the writing material for
  blog posts and interview stories.
- Decisions get a "why", not just a "what".

---

## Status

- **Current phase**: v0.5 complete (v0.1.0 through v0.5.0 tagged).
  The SPEC roadmap is fully shipped; anything further is new scope and
  starts with a SPEC amendment and fresh issues.
- **What works today**: bounded MPSC `RequestQueue<T>` with backpressure,
  cancellation, and close/drain semantics; injected `Clock` abstraction
  (`SteadyClock` production, `SimulatedClock` manual advance); canonical
  `CacheKey`; complete `ResponseCache` (issue #2 done): get/set/erase,
  per-entry TTL, and LRU eviction under a byte cap with deterministic
  eviction order; complete scheduler stack (issue #3 done): pure decision
  core, threaded driver, worker pool, benchmarks; per-client token-bucket
  rate limiting in front of the ingress queue (issue #15, merged);
  complete Prometheus metrics (issue #17 done): primitives, gateway
  instrumentation with the metrics-on/off invariance test, /metrics
  endpoint; complete trace record/replay (issue #4 done): canonical
  binary format, live-run recording, replay harness with divergence
  reports, replay CLI, committed fixture, and the CI replay gate;
  Ollama backend adapter with minimal JSON helpers (issue #24, merged);
  arena seed derivation and portable seeded role assignment (issue #5
  part 1, merged); pure werewolf game state machine with exact event
  streams (issue #5 part 2, merged); agent layer - per-role prompt
  templates, response parser, retry-then-default fallback policy (issue
  #5 part 3, merged); match runner driving full matches through the
  gateway with parallel per-phase fan-out and recorded matches
  replaying kClean (issue #5 part 4, merged); trace annotation records
  carrying match metadata (part 5a, merged); match reconstruction from
  the trace alone plus the `verify` CLI printing the transcript hash
  (part 5b, merged); spectator rendering with default and omniscient
  views plus the `spectate` and `match` CLI commands (part 5c, PR
  open); 297 tests plus the fixture replay gate, all time-dependent
  behavior stepped on the simulated clock with zero sleeps outside the
  real-clock integration and I/O paths.
- **Next issue up**: issue #36 (leaderboard core: mixed-model matches,
  tournament runner, verified aggregation), then issue #37 (match
  browser web UI). Both planned with full acceptance criteria; SPEC
  sections 5.1/5.2 are the scope contract. Issue #36 plan: PR 1 SPEC +
  hygiene (merged), PR 2 per-seat model roster + meta schema v2
  (merged), PR 3 tournament runner (merged), PR 4 leaderboard
  aggregation (merged, issue closed). Issue #37 (match browser): both
  PRs merged, issue closed, v0.5.0 tagged and released.
- **Host note**: Ollama 0.32.7 is now installed via Homebrew with
  llama3.2:1b pulled (1.3 GB in ~/.ollama), left in place for future
  demo recordings; the serve process is not left running.

---

## Session log

### 2026-08-04 - Project conceived, scope defined

**Shipped**
- SPEC.md: full vision, architecture, acceptance criteria per engine
  feature, determinism model (seeding, recording, identical-replay
  definition, divergence reporting), roadmap v0.1-v0.5, non-goals, tech
  constraints.
- CLAUDE.md: standing workflow rules for all future sessions.
- PROGRESS.md: this file.
- Scaffold: CMake C++20 project, hello-world `replayarena` binary, one
  passing GoogleTest via FetchContent (pinned), `.clang-format`,
  `.clang-tidy`, `.gitignore`, MIT LICENSE, README with architecture
  diagram and roadmap.
- CI: GitHub Actions workflow building and running tests under ASan and
  TSan on every PR and push to main, plus a clang-format gate.
- Five issue drafts in `.github/ISSUE_DRAFTS/` (queue, cache, scheduler,
  trace/replay, werewolf loop) to be opened as real GitHub issues.

**Decisions**
- HTTP dependency: cpp-httplib, chosen over Boost.Beast and libcurl.
  Why: single header-only MIT dep covering both client (backend adapters)
  and server (/metrics); blocking I/O is acceptable because the gateway
  owns its own worker pool and HTTP sits outside the deterministic core.
  Beast would drag in Asio and shift the project's center of gravity to
  I/O plumbing; libcurl would still need a second dep for the server side.
- Determinism model: logical clock owned by the scheduler; wall time
  banned as a decision input; worker completion order treated as a
  recorded input event rather than a hidden interleaving. This is the
  design bet the whole replay story rests on.
- No exceptions across module boundaries; `Result<T, Error>`-style returns
  at module APIs. Matches safety-critical habits and keeps failure paths
  visible in signatures.
- GoogleTest via FetchContent pinned to v1.15.2 rather than a system
  package, so CI and local builds agree byte-for-byte.
- Repo slug jakeobr1en/replayarena baked into badges and links.
- Rate limiting scheduled with v0.2 (not v0.1) because it needs the clock
  abstraction the scheduler introduces.

**Dead ends**
- `gtest_discover_tests` default mode runs the test binary at build time
  with a 5s timeout; sanitizer-instrumented binaries can blow past that on
  first launch. Fixed with `DISCOVERY_MODE PRE_TEST` + `DISCOVERY_TIMEOUT
  60` in tests/CMakeLists.txt.
- Both sanitizers are unusable locally on this host (macOS 26.5, Apple
  clang 17.0.0, arm64). ASan hangs forever at startup: sampling shows its
  own init deadlocking - `AsanInitInternal -> InitializeShadowMemory ->
  MemoryRangeIsAvailable -> get_dyld_hdr ->
  dyld_shared_cache_iterate_text_swift -> _Block_copy -> malloc ->
  __sanitizer_mz_malloc`, i.e. ASan's malloc interposer re-enters ASan
  init before init finishes. TSan segfaults immediately (exit 139, no
  output). Conclusion: sanitizer verification is CI-only (Ubuntu,
  GCC 13 + Clang 16) until Apple ships a fixed runtime. Cost: ~45 minutes
  of diagnosis; the recursive-init stack trace is good writing material.

### 2026-08-04 - Repo published, CI shaken out, issues opened

**Shipped**
- Repo live at github.com/jakeobr1en/replayarena; initial history pushed.
- First CI run green across the whole matrix (clang-format + ASan/TSan x
  GCC 13/Clang 16) on the first attempt; GCC's -Wconversion had nothing
  to say about the scaffold. The real shakeout comes with issue #1 code.
- Bumped actions/checkout v4 -> v5 to clear Node 20 deprecation warnings
  that annotated every job.
- Issues #1-#5 opened from the drafts; numbers match the draft numbering
  exactly, so all cross-references (#1 in #3, #3 in #4, #4 in #5) hold.
- Branch protection on main: PRs required, all five CI checks required,
  zero required approvals (solo repo: self-merge allowed, direct push
  blocked; requiring approvals would deadlock a single maintainer).

**Decisions**
- Issue #3 gained an acceptance criterion: benchmark the single decision
  thread's throughput ceiling (decisions/sec, zero-latency backend) and
  publish it next to the expected request rate. The single-decision-thread
  scheduler is the determinism bet; the measured headroom is the prepared
  answer to "doesn't one scheduler thread bottleneck you?"

### 2026-08-04 - Issue #1: bounded MPSC queue shipped

**Shipped**
- `src/gateway/cancel_token.h` + `src/gateway/request_queue.h`: bounded
  MPSC ring-buffer queue, pre-allocated storage (no hot-path allocation),
  try_push/push-with-deadline/pop-with-deadline/close, per-request
  CancelToken, Stats counters (pushed/popped/skipped_cancelled) that later
  feed the queue-depth metric.
- 13 unit tests (single-threaded semantics of every result path) plus 3
  concurrency tests: 1600-request producer storm with ~30% concurrent
  cancellation asserting exactly-once delivery and conservation
  (popped + skipped_cancelled == pushed), close-wakes-blocked-producers,
  and a 20-round randomized-close-point conservation test. Stress suite
  repeated 25x locally without a failure; all PRNG seeds fixed.

**Decisions**
- Mutex + two condition variables around a ring buffer, not lock-free.
  Why: correctness and TSan-provability first; the queue feeds a scheduler
  that makes decisions single-threaded anyway, so queue throughput is not
  the system bottleneck. Revisit only with a measured need.
- Cancellation race semantics: delivery wins. A request popped before its
  token is cancelled counts as delivered; in-flight cancellation is the
  consumer's job (scheduler, issue #3). This keeps the queue's
  exactly-once terminal-status contract crisp and testable.
- Cancelled entries free their slot when the consumer skips them, not at
  cancel() time. cancel() stays wait-free and never touches the queue
  lock; the cost is that a cancelled entry can occupy a slot briefly.
- Deadlock watchdog for concurrency tests is ctest's per-test TIMEOUT
  property rather than in-test watchdog threads; a hang fails CI instead
  of hanging it.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-04 - Issue #2 stage 1: response cache get/set/erase

**Shipped**
- `src/gateway/cache_key.h`: canonical request identity. Length-prefixed
  fields (embedded NULs safe, no boundary confusion), sampling params
  sorted by name then value so call-site order cannot matter.
- `src/gateway/response_cache.h`: thread-safe get/set/erase behind a
  shared_mutex; hits/misses as atomics (mutated under the shared lock);
  size_bytes accounting (key + payload, exact across overwrite and erase);
  Stats already carries evictions/size_bytes so stages 2 and 3 do not
  break the API.
- 15 new tests including a torn-read check under 8-thread mixed load and
  an identical-ops-produce-identical-caches determinism sanity test.

**Decisions**
- Deviation from the issue draft, on purpose: the cache key is the
  canonical byte string itself, not a SHA-256 of it. Nothing needs a
  content hash until the trace recorder (issue #4) does divergence
  reports, and hand-rolling crypto in a cache PR is the wrong place for
  it. When SHA-256 arrives for traces, keying can switch to the digest if
  the memory ever matters. Noted in the PR description.
- std::hash is used only for bucket placement inside the map and is never
  recorded, so unordered-container iteration order cannot leak into
  replayable state.
- CLAUDE.md gained a rule (separate docs PR): sessions end with the
  branch pushed and the PR URL printed.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-04 - Issue #2 stage 2: TTL and the Clock abstraction

**Shipped**
- `src/gateway/clock.h`: `Clock` interface (monotonic `now()`),
  `SteadyClock` (production; the single place wall time enters the
  system), `SimulatedClock` (manual `advance()`, atomic, thread-safe, no
  background progression). Shared infrastructure for the scheduler (#3),
  rate limiter, and replay harness (#4).
- Response cache stage 2: per-entry TTL evaluated only against the
  injected clock. Expiry boundary defined as now() >= set_time + ttl
  (visible strictly before, gone at the boundary). Expired entries are
  never returned; reclaimed lazily on access and in bulk via `sweep()`.
  Overwrites replace the expiry (set without ttl makes an entry
  immortal). New `expirations` stat, kept separate from stage 3's
  `evictions`.
- 15 new tests (45 total): clock unit tests (including a
  concurrent-advance loss check), TTL boundary tests stepped to exact
  nanosecond instants, lazy-reclaim accounting, sweep idempotence, and a
  same-ops-same-clock-steps determinism check. The stress test now runs
  a dedicated clock-advancer thread so expiry races get/set/erase/sweep
  under TSan. Zero sleeps in any TTL test.
- Mechanical enforcement of the wall-clock ban: grep for
  steady_clock/system_clock/high_resolution_clock over src/ returns hits
  only in clock.h. Worth automating as a CI step when a third component
  starts using the clock.

**Decisions**
- Clock vocabulary reuses std::chrono::steady_clock's time_point/duration
  types rather than inventing a parallel unit system: free interop with
  cv waits and chrono literals, zero conversion code. The determinism
  boundary is who calls now(), not the type of the timestamp.
- SimulatedClock is an atomic counter, not mutex-guarded: advance() and
  now() are wait-free, so tests can advance time from a separate thread
  while workers hammer the cache, which is exactly what the stress test
  does.
- get() on an expired entry re-checks under the exclusive lock before
  reclaiming: between the shared-lock observation and the upgrade, a
  set() may have replaced the entry with a fresh one, which must not be
  reclaimed. This upgrade race is the kind of bug TSan does not catch
  (it is a logic race, not a data race), so it is pinned by the
  OverwriteReplacesTtl test instead.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-07 - Issue #2 stage 3: LRU byte cap; issue #2 complete

**Shipped**
- LRU eviction under a configurable byte cap (`ResponseCache(clock,
  max_size_bytes)`; nullopt = unbounded). set() evicts least-recently-used
  entries until the invariant size_bytes <= cap holds, so size never
  exceeds the cap after set returns. "Use" = hit or set. Recency lives in
  an intrusive std::list of pointers into the map's keys (node-based map,
  stable addresses); eviction order is a pure function of the operation
  sequence, never of unordered_map iteration order.
- Oversized-entry semantics: an entry larger than the whole cap is
  admitted and then immediately evicted by the same invariant loop; the
  cache ends empty and the eviction is counted. No special-case rejection
  path to test separately.
- Expired-but-unreclaimed entries keep their list position and are
  evicted like any other entry (counted as evictions, not expirations);
  the two stats stay strictly separate.
- 9 new tests (54 total): exact eviction-order assertions, recency
  refresh via get and via overwrite, cap invariant held across every set,
  oversized entry, expiry/eviction stat separation, and a two-instance
  determinism test asserting key-by-key survival agreement (counts alone
  could mask same-count-different-keys divergence). Stress test now runs
  with the cap at half the working-set size, so eviction races TTL
  expiry, erase, and sweep under TSan; a sampled cap-invariant check
  runs inside the worker loop.

**Decisions**
- Dropped shared_mutex for a plain mutex (own refactor commit before the
  feature). LRU touch makes every hit a writer, so shared locking would
  only help miss-heavy loads nobody has measured a need for; the plain
  mutex also deleted stage 2's shared-to-exclusive reclaim dance and the
  atomic hit/miss counters - less machinery, one less subtle race to
  reason about. Revisit only with v0.2 metrics showing contention.
- Digest keying deliberately not revisited (per issue #2 note): key bytes
  are visible in size_bytes accounting and nothing suggests they matter
  yet.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-07 - v0.1.0 tagged; issue #3 part 1: interfaces and mock backend

**Shipped**
- Tagged and released v0.1.0 (queue, cache, CI/sanitizers).
- `src/gateway/request.h`: `Request` (id, client, model, prompt, deadline,
  cancel token), `BackendResponse`, `Batch`. Submitter-assigned unique
  request ids are the identity that traces, events, and responses share.
- `src/gateway/backend.h`: `Backend` interface. Contract: synchronous
  execute() from worker threads, thread-safe, exactly one response per
  request in order, failures reported in-payload (no exceptions across
  the boundary), and output bytes must never be shaped by clock reads.
- `src/gateway/scheduler_events.h`: the decision stream. Seven event
  types as a std::variant, each with defaulted equality (equality is
  load-bearing: replay divergence detection in #4 is event comparison);
  `SchedulerEventSink` interface + `NullEventSink` (also the baseline for
  measuring recording overhead later).
- `src/gateway/mock_backend.h`: deterministic mock. Output is FNV-1a of
  (seed, model, prompt) with explicit little-endian seed mixing and field
  separators, so bytes are identical across platforms, instances, and
  batch positions. Optional simulated latency is a real sleep on the
  worker thread: it models work, never shapes bytes or decisions.
- 13 new tests (67 total): mock determinism across calls/instances/batch
  positions, field-boundary and endianness-stability checks, and event
  equality semantics (tick, payload kind, batch member order, and
  rejection reason all participate; a reordered batch is a divergence,
  not an equivalent batch).

**Decisions**
- Issue #3 split into three PRs: interfaces + mock backend (this one),
  scheduler core + worker pool, benchmarks. Keeps each diff reviewable
  and lets the scheduler PR land against already-stable interfaces.
- BatchCompleted is an explicit event: worker completions re-enter the
  scheduler as inputs, so the order the decision thread processes them
  is recorded data, not hidden interleaving. This is the design bet from
  SPEC.md section 6 becoming API.
- MockBackend latency is real sleep, not simulated-clock time: workers
  hold no clock, and the point is to occupy a worker thread so batching
  is observable. Zero in tests, nonzero only in benchmarks.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-07 - Issue #3 part 2: the pure scheduler core

**Shipped**
- `src/gateway/scheduler_core.h`: the gateway's decision core. No
  threads, no locks, no waits, no clock - time is an argument. Inputs
  (on_arrival / on_completion / on_time) return a SchedulerStep (batches
  to dispatch, terminal outcomes to deliver); every decision is emitted
  to the event sink with a strictly increasing logical tick.
  next_wakeup() tells the future driver when a time-based trigger could
  fire, so the driver never invents timing decisions of its own.
- Policy: EDF with arrival-order tie-break; dispatch on any of full
  batch, head waited max_wait, or last-safe-moment slack trigger
  (now + estimated_batch_latency + slack_margin >= head deadline);
  infeasibility rejection at arrival and again at formation time;
  cancellation observed at arrival and formation (in-flight cancellation
  is v0.3 scope).
- 20 tests pinning exact behavior: trigger boundaries tested at the
  exact instant either side, EDF and tie-break order asserted on
  BatchFormed member lists, formation-time rejection when a worker
  frees too late, cancelled entries not consuming batch capacity,
  next_wakeup semantics (min of triggers, nullopt when input-only,
  clamped to now), strictly increasing ticks, exactly-once terminal
  outcomes, and a two-core identical-input determinism check that
  drains all dispatches through completions.

**Decisions**
- The scheduler is split into a pure core and a threaded driver
  (next PR) rather than one threaded class. The core is a deterministic
  function of (state, input, now): unit-testable to the exact event
  stream with no threads and no sleeps, and replayable by driving it
  from a trace (issue #4 needs exactly this seam). The driver will own
  blocking mechanics and make zero decisions.
- Feasibility boundary: a request needing exactly its remaining slack
  (now + estimate == deadline) is feasible; infeasible strictly after.
  Tested at the boundary.
- RequestOutcome.reject_reason is std::optional rather than a defaulted
  enum: a meaningless-but-set default value would silently participate
  in equality comparisons, and outcome equality is what the determinism
  tests (and later replay) rely on. Caught while writing the tests.

**Dead ends**
- None over the 30-minute bar; two test-config mistakes (relying on
  batch accumulation while max_wait defaulted to zero, i.e.
  dispatch-immediately) were caught by the first local run.

### 2026-08-09 - Issue #3 part 3: worker pool and threaded driver

**Shipped**
- RequestQueue gained indefinite push()/pop() overloads (block until
  space/item or close) for producers whose items must never be dropped -
  worker completions - and for the scheduler thread's idle wait.
- SchedulerCore gained shutdown semantics: begin_shutdown() rejects all
  pending (EDF order, kShutdown) and blocks future dispatch; arrivals
  during shutdown are rejected on sight; shutdown_complete() lets the
  driver wait out in-flight batches. Shutdown is a decision, so it lives
  in the core, not the driver.
- `src/gateway/worker_pool.h`: fixed-size, condition-variable driven, no
  busy-wait. Workers execute batches synchronously and hand results to a
  callback; they decide nothing.
- `src/gateway/scheduler.h`: the threaded driver. Every input converges
  on ONE bounded MPSC queue (issue #1's, via a variant element type):
  submissions from any thread, completions from workers, the shutdown
  command. A single scheduler thread drains it, feeds the pure core, and
  executes what the core returns. Timer waits use core.next_wakeup() as
  the pop deadline, so even wake-up timing is the core's decision.
  submit() is non-blocking with kAccepted/kQueueFull/kShutdown;
  kAccepted guarantees exactly one outcome.
- Shutdown protocol (the part that took real design care): refuse new
  submissions -> core rejects pending -> wait for in-flight batches ->
  close queue -> drain leftovers (racing submissions get kShutdown
  outcomes via the core). Completions can never race the queue close
  because close happens only after in-flight hits zero.
- 19 new tests (106 total): queue overload semantics, core shutdown
  behavior, worker pool lifecycle, and 8 driver integration tests -
  4-thread submission storm with exactly-once outcome conservation,
  cancellation race legality, shutdown-mid-flight conservation, and one
  real-clock test proving max_wait batching actually batches (with
  CI-noise-tolerant assertions). Threaded suites repeated 20x locally
  clean; TSan verdict comes from CI.

**Decisions**
- SimulatedClock and real condition-variable waits do not mix: a driver
  blocking on a real cv cannot be woken by simulated time. Resolution:
  integration tests use max_wait=0 configs (no time-triggered paths) on
  SimulatedClock, time-triggered paths are pinned in the pure core tests,
  and exactly one real-SteadyClock integration test covers max_wait
  batching end to end. This is why the core/driver split exists.
- The pending pool inside the core is unbounded; ingress backpressure
  bounds admission upstream, but a slow backend with a fast scheduler
  could still grow pending. Known gap, documented; candidate fix is a
  pending cap wired to kQueueFull rejection inside the core. Deferred
  until metrics (v0.2) can show whether it matters.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #3 finished: benchmarks, and the bug they caught

**Shipped**
- bench/scheduler_bench.cpp: hand-rolled harness (a benchmark dep was
  not justified for sorted-vector percentiles). Scenarios: 1-at-a-time
  baseline, full driver on the same workload, driver ceiling with a
  zero-latency backend, pure-core ceiling. Lives outside src/ because
  measurement legitimately reads the wall clock.
- Reserved control-plane headroom in the ingress queue
  (try_push_if_below): physical capacity = queue_capacity +
  worker_count + 1; submissions capped below the reservation so worker
  completions and the shutdown command can never be crowded out by a
  submission flood.
- Pending-pool admission cap (max_pending, default 1024): a feasible
  arrival finding a full pool is rejected kQueueFull. Backpressure, not
  buffering: a backlog that cannot be served before its deadlines is a
  liability.
- Batch formation now consumes a contiguous prefix and erases it with
  one range erase instead of per-element front erases.

**The dead end that earned its keep (the writing material)**
- First benchmark run: driver "ceiling" of 3,377 req/s with a p50 of
  42.8 SECONDS against a zero-latency backend, while the pure core did
  8.2M req/s. Two hypotheses, one wrong: (1) spinning submitters
  outracing workers' blocked push for freed queue slots - plausible,
  principled fix (reservation), measured result: no change. (2) Worked
  the arithmetic instead: ~4.8ms per batch matches a multi-megabyte
  memmove. Under flood the unbounded pending pool grew to ~190k
  entries (~23MB), and form_batch erased the vector front one element
  at a time - eight full-tail memmoves per batch. The "unbounded
  pending pool" gap documented two PRs earlier was not theoretical.
  Fix: admission cap + range erase. Result: 3,340 -> 2,400,000+ req/s
  (719x), p50 42.8s -> 0.09ms. The wrong hypothesis was kept anyway:
  the reservation is correct hardening for FIFO crowd-out regardless.

**Measured numbers (Apple M4 Pro, macOS 26.5, Apple clang 17, -O3,
2 runs, values stable within ~20%)**
- Baseline 1-at-a-time, 2ms-per-call backend: 343 req/s, p50 3.0ms
  (sleep overshoot included).
- Scheduler, same backend: 2 workers x batch 8: 10,375 req/s, p50
  9.2ms; 4 workers x batch 8: 20,498 req/s, p50 6.4ms. 30-60x the
  baseline; mean batch 8.00.
- Driver end-to-end ceiling (zero-latency backend): ~2.4M req/s,
  p50 0.09ms, mean batch 7.99.
- Pure core ceiling (batch=1, worst case decisions/request): ~8.1M
  req/s.
- The interviewer answer, prepared: the single decision thread
  sustains ~2.4M requests/sec end to end; a werewolf match generates
  tens of requests per second. Five orders of magnitude of headroom.

**Decisions**
- Bench latency measures accepted -> outcome, not first-attempt ->
  outcome: client backpressure wait is the client's cost, not the
  gateway's service time.
- Saturated closed-loop runs report queueing-inclusive latency; noted
  in output so nobody reads p50 as service latency.

### 2026-08-09 - Issue #15: per-client rate limiting (SPEC 4.4)

**Shipped**
- `src/gateway/rate_limiter.h`: thread-safe token bucket per client id.
  Buckets are born full (the initial burst is the point of a token
  bucket). Refill is lazy - computed on access from the injected Clock,
  no background thread - and pure integer arithmetic: whole tokens mint
  by dividing elapsed time by the per-token period, and the sub-period
  remainder stays encoded in the bucket's anchor time, so refill never
  drifts and no float participates in a verdict (SPEC section 6 float
  ban). Per-client overrides at construction; refund() for callers that
  acquire a token but fail admission anyway.
- Scheduler integration: `Config::rate_limit`
  (optional `RateLimiter::Settings`), checked in submit() in front of
  the ingress queue. Over-limit submissions return the new
  `SubmitResult::kRateLimited` and never consume a queue slot or a
  scheduling decision. Ingress kQueueFull after a successful acquire
  refunds the token.
- 16 new tests (125 total): exact-boundary minting (token at precisely
  one period, not one tick before), remainder carry across odd-sized
  steps, cap after long idle, no credit accrual while full, isolation,
  overrides, refund semantics, a two-limiter identical-script
  determinism check, a TSan-target stress test (8 threads racing a
  clock-advancer with verdict conservation asserted), and 2 driver
  integration tests.

**Decisions**
- Rate-limited submissions are pre-gateway rejections, same class as
  ingress kQueueFull: they never reach the decision core, so they emit
  no scheduler event. Events are produced only by the decision thread
  with its tick sequence; emitting from submit() threads would break
  that contract. RejectReason::kRateLimited stays reserved for any
  in-core use the trace design (#4) may find.
- Full buckets accrue no credit: while tokens == capacity the anchor
  tracks now. Otherwise a long-idle client would bank an unbounded
  burst, which defeats the limiter. Pinned by test, since this is the
  kind of off-by-a-period logic a TSan run says nothing about.
- Refund on failed admission: tokens meter admitted work, not attempts,
  so backpressure must not double-charge a client. Unit-tested at the
  limiter; the queue-full race is not deterministically reachable in a
  driver integration test, so the wiring is covered by inspection plus
  the unit tests.
- refill_period zero means "always full" (client unlimited) - a useful
  per-client override escape hatch and it keeps the division guarded.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #17 part 1: metrics primitives and exposition

**Shipped**
- Issue #17 opened (Prometheus metrics, SPEC 4.5), split into three PRs
  mirroring the issue #3 pattern: primitives, gateway instrumentation,
  /metrics endpoint.
- Issue #15 (rate limiter) merged to main after a fully green CI run
  (clang-format + ASan/TSan x GCC 13/Clang 16, zero reports).
- `src/gateway/metrics.h`: Counter and Gauge as single relaxed atomics;
  fixed-bucket Histogram with le-inclusive bounds, per-bucket atomic
  counts cumulated at render, and a CAS-loop atomic<double> sum.
  Instrument updates take no lock and never allocate, so recording a
  metric cannot block scheduling. MetricsRegistry owns instruments
  (deque-backed for stable references, idempotent re-registration by
  name + labels) and renders Prometheus text exposition; its mutex is
  held only at registration and render.
- 11 tests (136 total), including exact-string exposition assertions
  and an 8-writers-vs-render-loop stress test as the TSan target.

**Decisions**
- Exposition output is asserted as exact strings in tests, because the
  consumer is Prometheus, not a human: a formatting drift is a break,
  not a nit.
- Render order sorts by family name then label text, so the page is a
  deterministic function of instrument values regardless of
  registration order. Matches the house rule that unordered iteration
  never surfaces in observable output, and makes the endpoint test
  (part 3) a string comparison.
- Histograms expose buckets only; p50/p99 are derived by Prometheus
  from the buckets. No quantile math in the gateway, no float
  comparisons anywhere near a decision.
- A scrape racing updates may see count, sum, and buckets from slightly
  different instants: accepted as standard Prometheus scrape semantics
  (documented in the header) rather than fixed with a lock on the
  observe path, which would violate the wait-free requirement.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #17 part 2: gateway instrumentation

**Shipped**
- Part 1 (primitives) merged after a fully green CI run.
- Scheduler now takes an optional MetricsRegistry (nullptr = zero
  metrics work): queue depth gauge, batch size histogram,
  arrival-to-outcome latency histogram (kOk outcomes only), completed
  outcomes by status, core rejections by reason, and front-door
  refusals (rate_limited / queue_full) as a separate
  gateway_submit_rejected_total family, because a refusal that never
  entered the gateway is a different fact than a core rejection.
- CacheMetricsCollector: bridges ResponseCache::stats() to registry
  counters at scrape time by delta (monotonic, as Prometheus requires);
  the cache hot path carries zero metrics work.
- The SPEC 4.5 gate as a test: scheduler event streams compare equal
  with metrics on and off. 5 new tests (141 total).
- Bench: driver-ceiling scenario with a live registry. Measured (M4
  Pro, -O3, 3 runs): 2.6-3.8M req/s both with and without metrics, no
  consistent winner - instrumentation cost is below run-to-run noise.

**Decisions**
- Latency is measured arrival-to-outcome on the scheduler thread, not
  submit-to-outcome: both ends of the interval happen on one thread, so
  the arrival-stamp map needs no lock and metrics add no
  synchronization anywhere. The excluded ingress-queue wait is what the
  bench measures separately.
- Instruments are registered in the member-init list, before the
  scheduler thread starts, because that thread reads the pointers. The
  rate limiter stays in the ctor body (submit-thread only); same
  pattern, different owner, and mixing them up would be a data race the
  invariance test cannot catch.
- Latency observed only for kOk outcomes: a reject storm would
  otherwise drag p50 toward zero and make the histogram lie about
  service latency.

**Dead ends**
- First comparison run showed metrics-on 2x FASTER than metrics-off -
  obviously wrong, and worth the diagnosis time: the first
  ceiling-scale run in the process pays cold-cache/page-fault costs
  that swamp the effect being measured, so whichever scenario ran
  second looked faster. Order-swapping confirmed it followed position,
  not scenario. Fix: a discarded warm-up run before the measured
  ceiling rows. Under the 30-minute bar, but recorded because it is a
  benchmarking trap worth remembering.

### 2026-08-09 - Issue #17 part 3: /metrics endpoint; SPEC 4.5 complete

**Shipped**
- Part 2 (instrumentation) merged after a fully green CI run.
- cpp-httplib v0.53.0 as the single third-party HTTP dependency,
  exactly as pre-justified in SPEC section 7: FetchContent pinned by
  URL hash (googletest discipline), feature-autodetect options forced
  off so builds do not depend on what a machine has installed, header
  included as SYSTEM to keep it exempt from the project -Werror wall.
- `src/gateway/metrics_endpoint.h`: MetricsEndpoint serves
  registry.render() on GET /metrics from a dedicated listener thread,
  with a before_scrape hook as the seam for scrape-time collectors
  (CacheMetricsCollector plugs in there). OS-assigned port by default,
  fixed-port overload for production.
- 4 real-socket loopback tests (145 total): body and content-type match
  render() exactly, hook observed, live updates visible across scrapes,
  404 handling, idempotent stop.

**Decisions**
- The endpoint holds `const MetricsRegistry&` and the scrape path is
  hook + render only: no instrument registration is reachable from
  HTTP, so a scrape cannot even take the registration path of the
  registry mutex story, let alone touch scheduling.
- Loopback tests bind port 0 (OS-assigned) so parallel ctest runs and
  CI containers cannot collide on a fixed port.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - v0.2.0 released; issue #4 part 1: trace format

**Shipped**
- Issue #17 part 3 merged (fully green CI, including cpp-httplib's first
  run under TSan - zero reports); v0.2.0 tagged and released.
- Issue #4 plan posted on the issue: replay drives the pure
  SchedulerCore with recorded inputs (the core/driver split exists for
  this seam); three PRs - format, recording integration, replay harness.
- `src/gateway/trace.h` + `trace_file.h`: record model (header with
  version/seed/git-hash/config snapshot; arrival/completion/time/
  shutdown inputs with their timestamps; events; outcomes) and a
  canonical binary codec - little-endian via explicit shifts,
  length-prefixed strings, i64 nanosecond timestamps, fixed on-disk enum
  tags. Append-only framed container streamable to any ostream;
  bounds-checked reader with corruption as a verdict distinct from
  mismatch. SchedulerConfig gained defaulted equality (trace headers
  need config snapshot comparison).
- 15 tests (160 total), including a truncation sweep that cuts the trace
  at every byte offset.

**Decisions**
- Truncation at an exact frame boundary reads as a shorter valid trace,
  accepted on purpose: any length-framed append-only format has this
  property, and a trailer marker would break crash-tolerant streaming
  (a crashed recorder can never write one). Semantic completeness -
  shutdown present, every accepted request carrying an outcome - belongs
  to the replay harness (part 3). Documented in trace_file.h and pinned
  by the truncation-sweep test, which distinguishes boundary cuts from
  mid-frame cuts.
- Cancel tokens are runtime state, not data: TraceArrival records no
  token. How cancellation observations replay (pre-cancelling tokens for
  requests whose recorded stream shows a RequestCancelled event, or
  promoting cancellation to an explicit core input) is a part-3
  decision, noted in trace.h.
- On-disk enum tags and record kinds are fixed constants, decoupled from
  std::variant order and enum declaration order, so refactors cannot
  silently change the format.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #4 part 2: recording live runs

**Shipped**
- Part 1 (trace format) merged after a fully green CI run.
- `src/gateway/trace_recorder.h`: TraceRecorder implements the event
  sink and exposes record_* hooks. The Scheduler takes an optional
  recorder, records every core input just before the core consumes it
  and every outcome as delivered, and rewires the core's sink through
  the recorder (forwarding to the user's sink). All writes happen on
  the scheduler thread in processing order - no locking, and the trace
  is in exactly the order replay will re-feed.
- Scheduler::effective_core_config() made public: trace headers must
  snapshot the config the core actually runs with (max_inflight
  overridden with worker_count), not the requested one.
- 3 tests (163 total), the load-bearing one being
  IdenticalRunsProduceIdenticalTraceBytes: two identical sequential
  workloads record byte-identical traces. That is the property part 3's
  replay stands on.
- Recording overhead measured (M4 Pro, -O3, 3 runs, memory-backed
  stream): the zero-latency ceiling drops from 2.8-4.3M req/s to a
  consistent 1.3-1.4M req/s - about half the saturated ceiling, ~0.45us
  and ~175 bytes per request (35 MB per 200k requests). At realistic
  request rates the cost is negligible; the ceiling number is the
  honest worst case.

**Decisions**
- The recorder is wired as the core's sink with a forward pointer to
  the user's sink, set by the driver before the scheduler thread
  starts. Alternative rejected: making callers pass the recorder as
  the events argument themselves - forgetting would silently record a
  trace with no events, a footgun the constructor wiring eliminates.
- Inputs are recorded before the core consumes them, outcomes as
  delivered, so record order equals processing order by construction
  rather than by sorting after the fact.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #4 part 3a: replay works; the project's claim holds

**Shipped**
- Part 2 (recording) merged after a fully green CI run.
- `src/gateway/replay.h`: replay_trace() rebuilds a SchedulerCore from
  the header's config snapshot, feeds it the recorded inputs, and
  compares emitted events and outcomes record-by-record. Verdicts are
  disjoint (kClean / kDivergence / kCorrupt); a divergence carries the
  record index, recorded tick, component, rendered expected/actual,
  SHA-256 fingerprints of both canonical encodings, and the trailing
  window of matched records.
- `src/gateway/sha256.h`: hand-rolled FIPS 180-4, tested against
  standard vectors including both padding boundaries. In-tree because a
  crypto dependency for one digest fails the SPEC section 7 bar.
- 16 tests (179 total): recorded driver runs replay clean 10x; runs
  with cancellations replay clean (including a racy mid-flight
  cancellation run); corruption reports as corruption; all four
  fault-injection acceptance cases produce the right component, tick,
  and differing hashes; first-mismatch semantics pinned exactly.

**Decisions**
- Cancellation replay: a recorded RequestCancelled event pins which
  input's processing observed the cancel; replay reconstructs a token
  per arrival and cancels it just before feeding that input. No new
  record kind and no core changes needed - the decision stream already
  contains the information. Promoting cancellation to an explicit core
  input remains an option if in-flight cancellation (v0.3+) needs it.
- Fault-injection tests run on a synthesized core-driven trace (helper
  writes records exactly as the driver does) because a deterministic
  3-member batch is trivial with direct core control and impossible to
  arrange race-free through the threaded driver. The driver path is
  covered by the record-and-replay-clean tests; the synthesized path
  also proves replay works on traces the driver did not produce.
- The racy-cancellation test asserts a meta-property: the recording of
  a racy run is timing-dependent, but replaying whatever got recorded
  must be clean regardless of which way the race went. That is the
  determinism claim in its strongest form.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #4 part 3b: replay CLI, fixture, CI gate

**Shipped**
- Part 3a (replay harness) merged after a fully green CI run.
- The replayarena binary is a real CLI now: `replay <trace>` (exit
  codes 0 clean / 1 divergence / 2 corruption per SPEC 4.6, full
  divergence report on stdout) and `record-fixture <trace>` (the
  canonical deterministic workload; fixed seed and git-hash string so
  regeneration is byte-identical unless behavior changed).
- tests/fixtures/fixture.trace committed (3.4 KB, 69 records, includes
  cancellations); new ctest trace_fixture_replay runs the real binary
  against it, so all four CI sanitizer jobs replay the fixture on every
  PR. Nondeterminism is now a build failure.
- Verified by hand before committing: regenerated fixture is
  byte-identical; one flipped bit replays as a divergence whose
  rendered summaries match but whose SHA-256s differ (the case the
  hashes exist for); truncation reports corruption, exit 2.
- Issue #24 opened for the Ollama adapter (split from #4, as planned).

**Decisions**
- The CI replay gate is a ctest, not a workflow step: it inherits every
  matrix job automatically, so the fixture replays under ASan and TSan
  on both compilers with zero YAML changes.
- The committed fixture doubles as the cross-platform determinism
  check: recorded on macOS/arm64, replayed on Linux/x86-64 in CI. If
  the canonical encoding were ever platform-dependent, this is the test
  that catches it.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #24: Ollama adapter; recorded traffic replays offline

**Shipped**
- Part 3b (replay CLI, fixture, CI gate) merged after a fully green CI
  run; issue #4 closed complete.
- `src/gateway/json_lite.h`: minimal JSON helpers - a string-literal
  emitter for hand-built request bodies and a top-level string-field
  extractor that walks the object token by token, skips nested values of
  any type, and decodes escapes (including \uXXXX surrogate pairs) to
  exact UTF-8. Malformed input is a nullopt verdict, never a guess.
- `src/gateway/ollama_backend.h`: OllamaBackend drives POST /api/generate
  over cpp-httplib with streaming off; temperature and seed rendered via
  std::to_chars so request bytes are a pure function of the value on
  every platform. backend.h gained kBackendErrorPrefix: adapter-detected
  failures (transport, non-200, unparseable reply) become in-payload
  error strings behind one documented prefix, so nothing throws across
  the boundary and failures land in traces like any other bytes.
- 30 new tests (209 total plus the fixture gate): 16 pinning the JSON
  codec exactly, 14 against a local cpp-httplib stub speaking the Ollama
  wire shape - exact request bytes with escaping and sampling options,
  exact response extraction, error mapping for status/parse/unreachable/
  read-timeout, a 4-thread concurrent-execute TSan target, and the
  issue's core claim as one test: a gateway run recorded through the
  adapter replays kClean after the stub server is destroyed.

**Decisions**
- JSON handled in-tree, not a dependency: the adapter needs exactly two
  operations (emit a string literal, extract one string field), and a
  JSON library for that fails the SPEC section 7 bar - the SHA-256
  reasoning again. The extractor is a real scanner because response
  bytes land in traces verbatim, so decoding must be exact or refuse.
- Sampling params (temperature, seed) are backend-level options, not
  per-request fields: Request carries no sampling params today, and
  adding them ripples into the trace format (TraceArrival encoding,
  format version bump, fixture regeneration). Deferred until the arena
  (v0.4) shows what per-request sampling it actually needs.
- Thread safety by construction: a fresh httplib::Client per execute()
  call, because one Client is not safe for concurrent requests over its
  connection. The extra loopback TCP connect per batch is noise next to
  model inference time; no lock, nothing to get wrong.
- Real-Ollama manual verification NOT performed this session: no Ollama
  on this host, and installing a multi-GB model server was out of scope
  for the sitting. Stated plainly in the PR; the stub-based
  record-then-replay-offline test proves the mechanics end to end, and
  the real-model run stays an open manual checkbox on issue #24.

**The CI failure that earned its entry (under the 30-minute bar, but
worth the writing material)**
- First push: ASan green on both compilers, TSan FAILED on both. The
  report: a data race in std::ctype<char>::narrow, reached from
  std::regex compilation inside cpp-httplib's parse_status_line, from
  the new 4-thread concurrent-execute test. Root cause: httplib parses
  status lines with a thread_local regex, and libstdc++ memoizes
  ctype narrow()/widen() results lazily in a shared per-facet cache
  with plain char writes - two threads compiling their first regex
  concurrently race on that cache. The writes store identical values,
  but an idempotent data race is still a data race, and the local test
  runs could never catch it (both sanitizer runtimes are broken on this
  macOS host; libc++ has no such lazy cache anyway). Fix:
  `src/gateway/ctype_warmup.h` warms every cache cell once,
  single-threaded, from the constructors of the two components that own
  HTTP threads (OllamaBackend, MetricsEndpoint - the latter had the
  same latent race under concurrent first scrapes, never fired because
  the endpoint tests scrape sequentially). Chosen over a TSan
  suppression: making lazy init not lazy removes the race; a
  suppression would only hide this one and anything else in that
  function forever.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - v0.3.0 released; issue #5 part 1: seeds and roles

**Shipped**
- Issue #24 (Ollama adapter) merged after the fully green re-run;
  v0.3.0 tagged and released - v0.3 scope complete, replay gate live in
  CI since part 3b.
- Issue #5 plan posted on the issue: five PRs (seeds+roles, game state
  machine, agents, match runner, spectator+verify), then the manual
  real-Ollama match demo. Not planning v0.5 details, per SPEC non-goals.
- sha256.h refactor (own commit): raw sha256_digest extracted,
  sha256_hex now renders it; existing vectors pin the split changed
  nothing.
- `src/arena/seeds.h`: sub_seed(master, name) = first 8 bytes of
  SHA-256(LE64(master) || name), little-endian - documented as part of
  the determinism contract and cross-checked against an independent
  SHA-256 implementation. SubSeededRng wraps mt19937_64 with hand-rolled
  below(bound) (rejection sampling) and Fisher-Yates shuffle.
- `src/arena/roles.h`: composition policy (N/4 wolves, one seer, rest
  villagers, N >= 5) and assign_roles() as pure functions of
  (master seed, player count).
- 18 tests (227 total plus the fixture gate) pinning exact values
  recorded on macOS/arm64 that CI re-asserts on Linux/x86-64: sub-seed
  derivation, raw and bounded draw sequences, a full shuffle
  permutation, complete role assignments at three player counts.

**Decisions**
- std::uniform_int_distribution and std::shuffle are banned from
  replayable code: both are implementation-defined, and libstdc++ and
  libc++ produce different values from the same engine. mt19937_64's
  raw output IS pinned by the standard, so the arena hand-rolls the two
  derived operations it needs, exactly once, in seeds.h. This is the
  issue #4 committed-fixture lesson applied before the bug instead of
  after it.
- Sub-seeds derive via the in-tree SHA-256 rather than ad-hoc XOR
  mixing: names become statistically independent streams, prefix names
  cannot collide (the fixed-width master prefix delimits them), and the
  derivation is trivially documentable as bytes.
- below(bound <= 1) returns 0 without consuming a draw: a forced
  outcome needs no randomness, and burning a draw on it would make
  stream positions depend on how many degenerate choices a game path
  hits. Pinned by test.
- Role enum values are fixed constants: roles land in transcripts and
  traces, so they are format, not implementation detail - same rule as
  the trace record kinds.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-09 - Issue #5 part 2: the pure werewolf state machine

**Shipped**
- Part 1 (seeds and roles) merged after a fully green CI run - the
  macOS-pinned draw values held on Linux under both compilers, so the
  portability design is proven, not assumed.
- `src/arena/game_events.h`: the transcript event stream (roles, night
  begins, wolf votes, seer inspections, deaths with cause and a
  tie_broken flag, day begins, statements, votes, match end), every
  payload with defaulted equality because replay verification diffs
  event streams - the scheduler_events pattern reused.
- `src/arena/werewolf_game.h`: WerewolfGame, the pure decision core.
  pending() lists the queries a stage needs (night: all living wolves
  plus the seer, one parallelizable batch; day: statements in seeded
  per-round speaking order, then votes), step() validates the whole
  answer batch against legal_targets() before mutating anything and
  appends events. Plurality resolutions with seeded tie-breaks; win
  check after every death; wolves win at parity.
- 18 tests (245 total plus the fixture gate): exact opening and night
  event streams, pinned speaking orders and tie-break victims, both win
  conditions at exact rounds, validation leaving state untouched on
  every error path, identical-script determinism event by event, and a
  scripted 8-player match running to a win with zero intervention.

**Decisions**
- Answers are position-matched to pending() rather than keyed by
  player: the pending order is deterministic, so agents can be queried
  in parallel and response ARRIVAL order can never touch game state -
  the same treat-completion-order-as-input discipline the scheduler
  uses, applied before the concurrency exists (the match runner in
  part 4 will fan these queries out through the gateway).
- Validate-then-mutate in step(): an invalid batch returns a status and
  changes nothing, pinned by a test that hammers every error path and
  then asserts pending() and the event log are untouched. The
  alternative (partial application with rollback) is exactly the kind
  of state machine that cannot be trusted to replay.
- The transcript is omniscient on purpose: wolf votes, seer verdicts,
  and roles are all recorded. Hiding information is the spectator's job
  (part 5 filters); the trace is the audit record and must contain
  everything, including a tie_broken flag showing exactly where seeded
  randomness participated.
- Tie-breaks and speaking orders each consume their own named sub-seed
  stream in game order, so identical answer histories draw identical
  values regardless of how many ties earlier rounds had - and
  below(bound <= 1) consuming no draw (part 1) is what keeps forced
  choices from shifting the streams.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-10 - Issue #5 part 3: the agent layer

**Shipped**
- Part 2 (game state machine) merged after a fully green CI run.
- `src/arena/agent_prompts.h`: prompt templates as pure functions of
  (game state, query, attempt). Canonical player names ("player<id>",
  doubling as gateway client ids in part 4), per-viewer transcript
  rendering (wolf votes shown only to wolves, seer verdicts only to the
  inspecting seer, roles only to their owner plus pack identities to
  wolves, death lines never reveal roles), and per-query instructions
  with the legal-choice list spelled out. Retry prompts append a suffix
  carrying the attempt number.
- `src/arena/agent_parser.h`: response parsing and the fallback policy.
  A target reply is valid iff it names exactly one distinct player
  (whole-word token match, ASCII case-insensitive, canonical names
  only - no leading zeros, no bare numbers) and that player is legal;
  statement replies are trimmed verbatim text, empty is malformed.
  default_answer() after max_attempts (FallbackPolicy, default 3):
  lowest-numbered legal target, or a fixed "(stays silent)" marker for
  statements. players_mentioned() extracted as its own function after
  clang-tidy flagged parse_answer over the cognitive-complexity
  threshold.
- 23 tests (268 total plus the fixture gate): exact prompt bytes for
  all four query kinds (the Prometheus-exposition reasoning: prompts
  are recorded request bytes, so drift is replay divergence, not a
  nit), visibility filtering asserted per role, every malformed-reply
  class from the issue's test plan (empty, garbage, out-of-roster name,
  dead/self target, multi-name injection shape, substring/boundary
  traps, overflow-length ids), prompt determinism across identical
  games, and a full match driven on default answers alone proving the
  worst-case model still completes a match.

**Decisions**
- Retry prompts differ per attempt BY DESIGN, not cosmetics: the
  gateway caches responses keyed on (model, prompt, params), so
  resending the identical prompt after a malformed reply would fetch
  the identical malformed completion from cache forever. The attempt
  number in the suffix makes every attempt a distinct cache key. Pinned
  by test as prompt == original + known suffix.
- Naming several players is malformed rather than first-name-wins: day
  statements quote other agents verbatim, so a reply that lists names
  is exactly the shape prompt injection produces; guessing which name
  was meant would convert injected text into legal votes. The parser
  refuses and the retry/default path handles it.
- Information hiding lives in the prompt layer, not the game: the
  transcript stays omniscient (the audit record), and render_event_for
  filters per viewer. The spectator (part 5) will apply the same filter
  idea for human viewers.
- Fallback defaults consume zero seed draws (lowest legal target, fixed
  silence marker): a rule fed by model misbehavior must not shift any
  RNG stream, or two runs differing only in how often a model babbled
  would diverge in unrelated tie-breaks.
- The clang-tidy naming warnings (camelBack functions) conflict with
  the codebase's established snake_case free functions and are
  warnings-only in CI; consistency with the existing code wins.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-10 - Issue #5 part 4: the match runner

**Shipped**
- Part 3 (agent layer) merged after a fully green CI run.
- `src/arena/match_runner.h`: run_match() drives one werewolf match
  through the gateway. It owns one Scheduler for the match's lifetime
  (one match -> one gateway trace by construction), submits each
  phase's queries in parallel before waiting on any (client id =
  player name), collects outcomes through a cv-guarded collector,
  parses replies, and applies the part-3 retry-then-default policy;
  submit refusals, gateway rejections, and malformed replies each burn
  one attempt. MatchStats accounts for every failure path separately.
  match_trace_header() builds trace headers from the effective core
  config so replay reconstructs the gateway that actually ran.
- 8 tests (276 total plus the fixture gate): a full cooperative match
  to a win through the real threaded gateway, identical-run transcript
  equality, different-seed sanity, bounded retry resolving on the
  final attempt, MockBackend-as-garbage falling back to defaults with
  exact attempt accounting (parse_failures == fallbacks *
  max_attempts), record-then-replay kClean on a run containing
  retries, and a real-SteadyClock parallel fan-out test with a backend
  that sleeps 1ms to force overlapping batches - zero deadline misses,
  zero fallbacks. MatchRunner suite repeated 20x locally clean; TSan
  verdict from CI.

**Decisions**
- Determinism through arrival-order independence, not scheduling
  control: answers are position-matched to pending() (the part-2
  design), all prompts for a phase are built from the same game state
  before any submission, and request ids are a monotonic counter in
  submission order. Worker interleaving can change batch composition
  in the trace between runs, but the transcript cannot change and the
  trace always replays kClean - pinned by test rather than assumed.
- The runner treats gateway failures (rejections, submit refusals) the
  same as malformed replies: one burned attempt, then the deterministic
  default. A match must complete even against a fully failing backend;
  the trace records what actually happened either way.
- The scripted "cooperative" test agent extracts the first name from
  the prompt's own "Legal choices:" line rather than knowing the game:
  the test then exercises the full prompt -> model -> parse loop, and
  a prompt-format drift breaks it visibly.
- step() refusing a runner-built batch is treated as unreachable-but-
  guarded (break, completed=false): the parser validates against the
  same legal_targets() contract step() enforces, so a refusal would
  mean a bug, not a game state - looping on it would hang the match.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-10 - Issue #5 parts 5a, 5b, 5c: the trace becomes the proof

**Shipped**
- Part 4 (match runner) merged after a fully green CI run.
- Part 5 split into three PRs (plan comment posted on the issue): the
  combined spectator + verify diff was far past the ~400-line bar, and
  verify needed a format capability first.
- Part 5a (merged): `TraceAnnotation` record kind 8 - the additive
  opaque key/value kind SPEC section 6 reserved, recorded and read by
  the gateway without interpretation and stripped by replay comparison
  wherever it appears. Format version unchanged; the committed fixture
  is byte-identical. `src/arena/match_meta.h` puts the arena's match
  parameters (player count, discussion rounds, max_attempts) under the
  `arena-werewolf-match-v1` key, and run_match records it before any
  gateway record. Deliberately minimal: seed lives in the header, model
  and deadlines live in the arrivals - nothing stored twice.
- Part 5b (PR open): `src/arena/match_replay.h` rebuilds a match from
  its trace alone. Layer 1: gateway replay must be kClean. Layer 2: the
  runner's decision procedure re-run against recorded arrivals and
  outcomes - same retry accounting, same fallbacks - with every prompt
  re-derived and compared byte-for-byte against the recorded request
  (arena-level divergence with SHA-256 fingerprints on mismatch).
  Semantic completeness (meta present, shutdown recorded, exactly one
  outcome per arrival) is checked here, where trace_file.h deferred it.
  `src/arena/transcript.h` gives the transcript a canonical encoding
  and SHA-256; `replayarena verify <trace>` prints the summary and
  hash with SPEC 4.6 exit codes.
- Part 5c (PR open): `src/arena/spectator.h` renders a transcript as a
  pure function of the transcript alone; default view is a village
  onlooker's (roles/wolf votes/seer hidden, deaths reveal the victim's
  role, final roles after the end), --omniscient shows everything
  including tie-break audit markers. CLI: `spectate <trace>
  [--omniscient]` (verifies first - an unverified trace is not
  rendered) and `match <trace-file> [flags]` running a real match
  through the gateway with the mock backend or --ollama HOST:PORT
  --model NAME. Malformed options exit 64, never silently defaulted.
- 21 new tests (297 total): recorded matches (cooperative, retried,
  fallback-heavy) reconstruct transcript-, stats-, and hash-identical
  to the live run; tampered prompts are arena divergences while
  tampered replies are gateway divergences; truncated recordings are
  incomplete, not clean; the transcript hash of a fixed default-driven
  game is pinned on macOS and re-asserted by CI on Linux; exact-string
  default and omniscient renderings; live and reconstructed matches
  render byte-identically in both views.

**Decisions**
- Match metadata rides IN the trace as an annotation rather than as
  CLI flags to verify or a sidecar file: the acceptance claim is that
  the trace is the self-contained auditable artifact, and a
  reconstruction that needs out-of-band parameters would quietly
  reconstruct a different match when handed the wrong ones. The
  annotation kind keeps the gateway format game-agnostic - it carries
  bytes it never interprets.
- Prompt bytes are re-derived and compared, not trusted: prompts are a
  pure function of (game state, query, attempt), so the recorded
  arrival either matches the reconstruction exactly or the trace was
  not produced by this code, config, and seed. This is what makes
  verify an integrity check rather than a pretty-printer, and it
  splits fault detection by layer: response tampering fails the
  gateway replay, prompt tampering fails the arena reconstruction.
- An id with no arrival record reconstructs as a submit refusal:
  refusals never reach the core, so they leave no trace record, but
  the live runner still burned the id and the attempt. Mirroring that
  exactly is why reconstructed MatchStats equal live MatchStats, which
  the tests assert field for field.
- Completeness-as-divergence: a frame-boundary truncation reads as a
  valid shorter trace by design (trace_file.h), so replay_match
  refuses it via the completeness checks instead of reconstructing a
  shorter match that verifies cleanly - the hash would otherwise
  attest to a match that never finished.
- Spectator rendering is a pure function of the transcript, called by
  both the live and replay paths: "live and replayed matches render
  identically" (acceptance criterion 5) then holds by construction,
  and the test pins the construction instead of chasing the property.
- spectate verifies before it renders: an unverified trace is not
  shown to a human, because a pretty rendering of a tampered match is
  exactly the failure mode the project exists to prevent.
- Death lines reveal the victim's role in the default view (the
  village turns over the body); the agent prompts never do. Human
  spectator drama and agent information hiding are different filters
  over the same omniscient transcript, which is why both live in
  filter functions and neither in the game.
- The best demo of a fallback policy is a model bad enough to need it:
  a 1b model that confesses "I am the werewolf" on day 1 and still
  produces a byte-verifiable match says more than a flawless run.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-10 - Issue #5 finale: a real model plays, the trace proves it

**Shipped**
- Parts 5b and 5c merged after fully green CI runs (the pinned
  transcript hash held on Linux under both compilers and sanitizers).
- The real-Ollama demo, previously deferred for lack of a model server
  on this host: installed Ollama 0.32.7 via Homebrew, pulled
  llama3.2:1b (1.3 GB), and recorded a real 7-player match with
  `replayarena match demo/ollama_match.trace --ollama localhost:11434
  --model llama3.2:1b --players 7 --seed 42`. The village won in round
  2 (measured on the M4 Pro: 7.9 s wall clock, 33 requests, 10
  retries, 4 fallbacks). The model server was then killed and `verify`
  reconstructed the match offline: exit 0, same transcript hash as the
  live run printed. That is the issue's final acceptance criterion
  observed directly.
- demo/ollama_match.trace committed (58 KB) with a new ctest
  (`ollama_demo_verify`) running the real binary against it, so every
  CI job re-verifies the real-model match offline forever - same
  pattern as the trace fixture gate.
- README: new "A verified match, end to end" section (spectate/verify
  the committed trace, record your own), and the roadmap table
  statuses fixed - they still said "v0.1 in progress" three releases
  later.
- 298 tests total. Full suite green locally; CI verdict on the PR.

**Decisions**
- The demo model is llama3.2:1b on purpose: small enough to download
  in a sitting, and its sloppiness is a feature - the recorded match
  shows retries and fallbacks doing real work (10 retries, 4 silences)
  and still verifying byte-exact, which is a stronger demo than a
  well-behaved model would give. It also produced the perfect
  transcript line: the werewolf opened day 1 with "I am the werewolf,
  and I will not be silenced." The fallback policy does not save a
  model from itself; it only guarantees the match completes.
- Verification of the acceptance box was done with the server
  deliberately stopped first, so "replays cleanly offline" is an
  observed fact, not an inference from the architecture.

**Dead ends**
- None over the 30-minute bar this session.

### 2026-08-10 - v0.5 planned: issues #36 and #37, SPEC amended

**Shipped**
- Real-Ollama demo PR merged; issue #5 closed; v0.4.0 tagged and
  released. Post-release status docs PR merged.
- v0.5 planning per the issues-before-code rule: issue #36
  (leaderboard core: per-seat model roster + meta schema v2,
  tournament runner with named sub-seed match derivation, aggregation
  counting only verified traces, plain per-role tallies) and issue #37
  (match browser: cpp-httplib server-side HTML over verified traces,
  reusing the CLI's rendering function; unverified traces flagged and
  never rendered; HTML escaping treated as load-bearing).
- SPEC sections 5.1/5.2 added as the scope contract (roadmap row
  updated); .gitignore gains .cache/ (clangd index had been sitting
  untracked in git status).

**Decisions**
- No Elo-style rating in v0.5, plain per-role counts: werewolf is a
  hidden-role team game, seat assignment dominates naive win rate, and
  a wrong number with authority is worse than an honest count. Seat
  rotation is seeded so no model owns a seat; rating models can be
  revisited when there is data worth modeling.
- The browser reuses render_transcript verbatim rather than growing a
  second HTML-native renderer: one renderer, two frontends, and the
  CLI/web agreement becomes a testable property instead of a
  maintenance promise.
- Issue #36 PR 2 (same session): per-seat model roster.
  MatchConfig.seat_models (empty = uniform), request.model per seat,
  match metadata schema v2 (arena-werewolf-match-v2) carrying the
  fully resolved roster - v1 still decodes, and the committed v1 demo
  trace keeps verifying (pinned by the existing CI gate plus a
  synthesized-downgrade test). Reconstruction checks every recorded
  arrival's model against the roster; a mismatch is an arena
  divergence like a prompt mismatch. verify prints the roster. 7 new
  tests (304 total): both codecs pinned with truncation sweeps,
  roster-count mismatch rejected, mixed-model match (cooperative and
  mute seats) reconstructing transcript-, stats-, and roster-exact,
  invalid rosters refusing to run, tampered arrival model caught.
- Issue #36 PR 3 (same session): tournament runner. Match seeds and
  seat rosters derive from one tournament seed (named sub-seeds:
  "match-<i>" for seeds, "seats-<i>" for the roster shuffle over the
  model list cycled across seats), planning functions pure and pinned
  exactly (macOS-recorded, CI-checked on Linux). tournament CLI writes
  match-<i>.trace per match plus a deterministic index.txt; the
  leaderboard will re-derive everything from traces because only
  verified traces count. 5 new tests (309 total) including a full
  3-match tournament whose traces all reconstruct kClean with rosters
  matching the plan and hash sets identical across same-seed reruns.
- Issue #36 PR 4 (same session): leaderboard aggregation, closing the
  issue. build_leaderboard verifies every input trace and counts ONLY
  clean ones with rosters; failures and rosterless v1 traces are
  excluded and reported by name. Seat-level per-side tallies (werewolf
  vs village-aligned), no blended rating; ordering is win-rate
  descending compared by integer cross-multiplication (no float in any
  ordering), ties by name; text percentages are integer permille
  arithmetic. leaderboard CLI scans a directory (sorted, so OS
  iteration order cannot leak into output), prints the table, writes
  leaderboard.json. 7 new tests (316 total): tallies equal direct
  seat-by-seat inspection, byte-deterministic output under input
  reordering, tampered trace excluded with totals dropping, v1 trace
  excluded with the documented reason, no-float ordering pinned, exact
  text and JSON renderings.
- The leaderboard's tampered-trace test found a real crash: a mid-trace
  byte flip can point a completion record at a batch the replayed core
  never dispatched, and on_completion asserts on that (correct for a
  live driver, fatal for a verifier fed untrusted bytes). Fixed in
  replay, the untrusted-input boundary: it tracks dispatched batches
  and reports foreign completions as structure divergences. Own fix
  commit with a regression test; all earlier tamper tests had flipped
  fields that kept inputs structurally valid, which is why this
  survived until an aggregation test flipped a random middle byte.
- Issue #37 PR 1 (same session): browser page rendering as pure
  functions (browser_pages.h) - html_escape on every interpolation
  (injection-shaped statements as fixtures), the match page embedding
  the CLI spectator's rendering escaped in <pre> (one renderer, two
  frontends, asserted), matches page linking only verified traces.
  6 new tests (322 total).
- Issue #37 PR 2 (same session): MatchBrowser server + serve CLI,
  closing the issue and v0.5 scope. Everything verified once at
  startup; handlers share only const data built in the constructor
  (no locks by construction); unverified or unknown names are the
  same 404 on /match/<name>; ctype warmup before the server pool's
  first concurrent regex parse (the issue #24 rule). serve binds
  127.0.0.1 on purpose - read-only but unauthenticated, so wider
  exposure is a deliberate reverse-proxy act, not a default. 6 new
  loopback tests (328 total) including byte-equality of served pages
  against the pure renderings (CLI/web agreement as an equation, in
  both views), injection-shaped statements served inert, 404s, and a
  4-thread concurrent-route TSan target. CLI smoke: served a recorded
  tournament directory, curled every route, corrupt trace excluded on
  the leaderboard and 404 on direct access.

**Dead ends**
- None over the 30-minute bar this session.

---

## Insights (one-liners worth expanding into posts)

- A leaderboard is a claim; a replayable trace is a proof.
- Determinism is not a feature you add, it is a list of things you ban:
  wall clocks, unordered iteration, unseeded RNG, hidden interleavings.
- Treating worker completion order as recorded input turns a race
  condition into data.
- The tool that checks your memory bugs can have its own: ASan on macOS 26
  deadlocks re-entering its own initializer through Apple's malloc zone
  hooks.
- A lock upgrade is a time machine: everything you observed under the
  shared lock is ancient history by the time you hold the exclusive one.
- TSan proves you have no data races, not that your races are benign;
  logic races need a test that makes the interleaving deterministic.
- Sometimes the best concurrency refactor is deleting concurrency: the
  LRU list turned every reader into a writer, and admitting that deleted
  a shared_mutex, two atomics, and a lock-upgrade race.
- A scheduler you can unit-test to the exact event stream is a scheduler
  you can replay: purity is not a style choice, it is the feature.
- The first benchmark of any new system is a bug report, not a number.
- A plausible fix that measures as no change is a hypothesis funeral;
  hold it, do the arithmetic, find the real one - then keep the good
  hardening anyway.
- An unbounded buffer is not generosity, it is deferred latency: cap it
  and let backpressure tell the truth.
- An idempotent data race is still a data race: libstdc++ lazily caches
  ctype conversions with plain char writes, and the fix is to make lazy
  initialization not lazy, not to teach the sanitizer to look away.
- A verifier that trusts the recorded inputs is a pretty-printer;
  re-derive everything derivable and compare bytes, and it becomes a
  proof-checker.
- If your container format can be silently truncated, completeness is a
  semantic check some layer must own on purpose - name that layer or
  the shortened artifact will verify cleanly.
