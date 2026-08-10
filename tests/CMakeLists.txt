include(FetchContent)

FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

# Do not let googletest inherit our -Werror set or install rules.
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# PRE_TEST: discover at ctest time, not build time. Sanitizer-instrumented
# binaries can exceed the 5s build-time discovery timeout on first launch.
# TIMEOUT acts as the watchdog for deadlock-prone concurrency tests.
function(replayarena_add_test name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE replayarena_gateway replayarena_options GTest::gtest_main)
  gtest_discover_tests(${name}
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 60
    PROPERTIES TIMEOUT 120)
endfunction()

replayarena_add_test(agent_parser_test)
replayarena_add_test(agent_prompts_test)
replayarena_add_test(arena_roles_test)
replayarena_add_test(arena_seeds_test)
replayarena_add_test(cache_key_test)
replayarena_add_test(cache_metrics_test)
replayarena_add_test(clock_test)
replayarena_add_test(json_lite_test)
replayarena_add_test(browser_pages_test)
replayarena_add_test(leaderboard_test)
replayarena_add_test(match_browser_test)
replayarena_add_test(match_meta_test)
replayarena_add_test(match_replay_test)
replayarena_add_test(spectator_test)
replayarena_add_test(tournament_test)
replayarena_add_test(match_runner_test)
replayarena_add_test(metrics_endpoint_test)
replayarena_add_test(metrics_test)
replayarena_add_test(mock_backend_test)
replayarena_add_test(ollama_backend_test)
replayarena_add_test(rate_limiter_test)
replayarena_add_test(replay_test)
replayarena_add_test(request_queue_test)
replayarena_add_test(request_queue_stress_test)
replayarena_add_test(sha256_test)
replayarena_add_test(response_cache_test)
replayarena_add_test(scheduler_core_test)
replayarena_add_test(scheduler_events_test)
replayarena_add_test(scheduler_metrics_test)
replayarena_add_test(scheduler_test)
replayarena_add_test(trace_recorder_test)
replayarena_add_test(trace_test)
replayarena_add_test(werewolf_game_test)
replayarena_add_test(worker_pool_test)

# The replay gate (SPEC 4.6): every test run - including all four CI
# sanitizer jobs - replays the committed fixture trace through the real
# binary. Divergence or corruption fails the build. Regenerate with
# `replayarena record-fixture tests/fixtures/fixture.trace` when behavior
# changes on purpose, and say so in the PR.
add_test(NAME trace_fixture_replay
         COMMAND replayarena replay ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fixture.trace)
set_tests_properties(trace_fixture_replay PROPERTIES TIMEOUT 60)

# The committed real-model demo match (issue #5 acceptance): recorded once
# against a local Ollama server, verified offline forever. The trace alone
# must reconstruct the match cleanly on every platform - no model server
# in CI, which is the point.
add_test(NAME ollama_demo_verify
         COMMAND replayarena verify ${CMAKE_SOURCE_DIR}/demo/ollama_match.trace)
set_tests_properties(ollama_demo_verify PROPERTIES TIMEOUT 60)
replayarena_add_test(response_cache_stress_test)
