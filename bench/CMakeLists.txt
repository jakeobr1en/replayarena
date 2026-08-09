# Benchmarks are built always (so they cannot rot) but run manually, in a
# Release configuration. They are not tests: no ctest registration.
add_executable(scheduler_bench scheduler_bench.cpp)
target_link_libraries(scheduler_bench PRIVATE replayarena_gateway replayarena_options)
