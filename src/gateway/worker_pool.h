#pragma once

#include "gateway/backend.h"
#include "gateway/request.h"

#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace replayarena {

// Fixed-size pool executing batches against a Backend (issue #3).
//
// Workers never busy-wait (condition-variable handoff) and never decide:
// they take the next queued batch, run it synchronously on the backend, and
// hand the responses to on_complete from the worker thread. The order
// completions arrive in is OS scheduling; the decision core records the
// order it processes them, which turns that nondeterminism into data
// (SPEC.md section 6).
//
// submit() is called by the scheduler thread only. The scheduler dispatches
// at most max_inflight_batches (= worker count), so the internal queue is a
// brief handoff buffer, not a backlog.
class WorkerPool {
 public:
  using CompletionFn = std::function<void(std::uint64_t batch_id, std::vector<BackendResponse>)>;

  WorkerPool(std::size_t worker_count, Backend& backend, CompletionFn on_complete)
      : backend_(backend), on_complete_(std::move(on_complete)) {
    assert(worker_count > 0);
    workers_.reserve(worker_count);
    for (std::size_t i = 0; i < worker_count; ++i) {
      workers_.emplace_back([this] { run(); });
    }
  }

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;
  ~WorkerPool() { stop(); }

  void submit(Batch batch) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      assert(!stopping_);
      queue_.push_back(std::move(batch));
    }
    ready_.notify_one();
  }

  // Drains queued batches, then joins all workers. Idempotent.
  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    ready_.notify_all();
    for (std::thread& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

 private:
  void run() {
    for (;;) {
      Batch batch;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) {
          return; // stopping and drained
        }
        batch = std::move(queue_.front());
        queue_.pop_front();
      }
      const std::uint64_t batch_id = batch.id;
      on_complete_(batch_id, backend_.execute(batch));
    }
  }

  Backend& backend_;
  const CompletionFn on_complete_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Batch> queue_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

} // namespace replayarena
