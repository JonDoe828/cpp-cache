#pragma once

#include <cstddef>
#include <future>
#include <vector>

namespace test_support {

template <typename Work>
void runConcurrently(std::size_t workerCount, Work work) {
  std::vector<std::future<void>> workers;
  workers.reserve(workerCount);
  // If a launch fails, the promise breaks the gate before the futures join.
  std::promise<void> start;
  const auto ready = start.get_future().share();
  for (std::size_t index = 0; index < workerCount; ++index) {
    workers.push_back(std::async(std::launch::async, [&work, ready, index] {
      ready.get();
      work(index);
    }));
  }
  start.set_value();
  for (auto &worker : workers)
    worker.get();
}

} // namespace test_support
