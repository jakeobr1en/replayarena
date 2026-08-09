#include "gateway/mock_backend.h"
#include "gateway/request.h"
#include "gateway/worker_pool.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace replayarena {
namespace {

Request req(std::uint64_t id) {
  Request request;
  request.id = id;
  request.model = "m";
  request.prompt = "p-" + std::to_string(id);
  return request;
}

// Collects completions from worker threads and lets the test wait for them.
class Completions {
 public:
  void add(std::uint64_t batch_id, std::vector<BackendResponse> responses) {
    std::lock_guard<std::mutex> lock(mutex_);
    batch_ids_.insert(batch_id);
    for (auto& response : responses) {
      responses_.push_back(std::move(response));
    }
    arrived_.notify_all();
  }

  bool wait_for_batches(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, std::chrono::seconds(10),
                             [this, count] { return batch_ids_.size() >= count; });
  }

  std::set<std::uint64_t> batch_ids() {
    std::lock_guard<std::mutex> lock(mutex_);
    return batch_ids_;
  }

  std::vector<BackendResponse> responses() {
    std::lock_guard<std::mutex> lock(mutex_);
    return responses_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::set<std::uint64_t> batch_ids_;
  std::vector<BackendResponse> responses_;
};

TEST(WorkerPool, ExecutesBatchAndDeliversCompletion) {
  MockBackend backend(42);
  Completions completions;
  WorkerPool pool(2, backend,
                  [&completions](std::uint64_t id, std::vector<BackendResponse> responses) {
                    completions.add(id, std::move(responses));
                  });

  pool.submit(Batch{7, {req(1), req(2)}});
  ASSERT_TRUE(completions.wait_for_batches(1));
  pool.stop();

  EXPECT_EQ(completions.batch_ids(), (std::set<std::uint64_t>{7}));
  const auto responses = completions.responses();
  ASSERT_EQ(responses.size(), 2u);
  // Output must match what the backend produces for the same content.
  EXPECT_EQ(responses[0].output, backend.execute(Batch{0, {req(1)}})[0].output);
}

TEST(WorkerPool, ManyBatchesAllCompleteAcrossWorkers) {
  MockBackend backend(42);
  Completions completions;
  WorkerPool pool(4, backend,
                  [&completions](std::uint64_t id, std::vector<BackendResponse> responses) {
                    completions.add(id, std::move(responses));
                  });

  constexpr std::size_t kBatches = 64;
  for (std::uint64_t b = 1; b <= kBatches; ++b) {
    pool.submit(Batch{b, {req(b * 10), req(b * 10 + 1)}});
  }
  ASSERT_TRUE(completions.wait_for_batches(kBatches));
  pool.stop();

  EXPECT_EQ(completions.batch_ids().size(), kBatches);
  EXPECT_EQ(completions.responses().size(), kBatches * 2);
}

TEST(WorkerPool, StopWithoutWorkJoinsCleanly) {
  MockBackend backend(42);
  WorkerPool pool(4, backend, [](std::uint64_t, std::vector<BackendResponse>) {});
  pool.stop();
  pool.stop(); // idempotent
}

TEST(WorkerPool, DestructorJoinsWithoutExplicitStop) {
  MockBackend backend(42);
  Completions completions;
  {
    WorkerPool pool(2, backend,
                    [&completions](std::uint64_t id, std::vector<BackendResponse> responses) {
                      completions.add(id, std::move(responses));
                    });
    pool.submit(Batch{1, {req(1)}});
    // No stop(): destructor must drain and join.
  }
  EXPECT_EQ(completions.batch_ids(), (std::set<std::uint64_t>{1}));
}

} // namespace
} // namespace replayarena
