#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#endif

namespace rex::graphics::gta4_native {

// A few helper threads that share the rows of one job with the calling thread,
// which returns only when every row is done. Rows are handed out in small
// chunks, so a helper on a slow core takes fewer of them instead of holding the
// caller back. One job runs at a time; a second caller does its rows alone.
class NativeRowWorkers {
 public:
  using RowFunction = void (*)(void* context, uint32_t row);

  explicit NativeRowWorkers(uint32_t helpers) {
    threads_.reserve(helpers);
    for (uint32_t i = 0; i < helpers; ++i) threads_.emplace_back([this] { Run(); });
  }
  ~NativeRowWorkers() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    start_.notify_all();
    for (auto& thread : threads_) thread.join();
  }
  NativeRowWorkers(const NativeRowWorkers&) = delete;
  NativeRowWorkers& operator=(const NativeRowWorkers&) = delete;

  // `function(row)` must be safe to call concurrently for different rows.
  template <typename Function>
  void ForEachRow(uint32_t rows, uint32_t chunk, Function&& function) {
    std::unique_lock job_lock(job_mutex_, std::try_to_lock);
    if (threads_.empty() || !job_lock.owns_lock() || rows <= chunk) {
      for (uint32_t row = 0; row < rows; ++row) function(row);
      return;
    }
    {
      std::lock_guard lock(mutex_);
      // The callable may be const; the cast back below restores its type.
      context_ = const_cast<void*>(static_cast<const void*>(std::addressof(function)));
      function_ = [](void* context, uint32_t row) {
        (*static_cast<std::remove_reference_t<Function>*>(context))(row);
      };
      rows_ = rows;
      chunk_ = std::max<uint32_t>(chunk, 1);
      next_.store(0, std::memory_order_relaxed);
      open_ = true;
      ++generation_;
    }
    start_.notify_all();
    Work();
    std::unique_lock lock(mutex_);
    // Every row has been claimed. Close the job so that a helper waking late
    // cannot join it, then wait for the ones still working.
    open_ = false;
    done_.wait(lock, [this] { return active_ == 0; });
  }

 private:
  void Work() {
    for (;;) {
      const uint32_t begin = next_.fetch_add(chunk_, std::memory_order_relaxed);
      if (begin >= rows_) return;
      const uint32_t end = std::min(rows_, begin + chunk_);
      for (uint32_t row = begin; row < end; ++row) function_(context_, row);
    }
  }
  void Run() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "GtaTexDecode");
#endif
    uint64_t seen = 0;
    std::unique_lock lock(mutex_);
    for (;;) {
      start_.wait(lock, [&] { return stopping_ || (open_ && generation_ != seen); });
      if (stopping_) return;
      seen = generation_;
      ++active_;
      lock.unlock();
      Work();
      lock.lock();
      if (--active_ == 0) done_.notify_all();
    }
  }

  std::mutex job_mutex_, mutex_;
  std::condition_variable start_, done_;
  std::atomic<uint32_t> next_{0};
  RowFunction function_ = nullptr;
  void* context_ = nullptr;
  uint32_t rows_ = 0, chunk_ = 1, active_ = 0;
  uint64_t generation_ = 0;
  bool open_ = false, stopping_ = false;
  std::vector<std::thread> threads_;  // Last: the threads use everything above.
};

}  // namespace rex::graphics::gta4_native
