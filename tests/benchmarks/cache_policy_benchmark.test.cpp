// Compares LRU, LFU, ARC, their K-admission variants, and LFU-Aging on three
// deterministic workloads. Only `put` supplies values. A `get` miss leaves
// the value unloaded.

#include "cache/ArcCache.h"
#include "cache/ICachePolicy.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using cppcache::cache::ArcCache;
using cppcache::cache::ICachePolicy;
using cppcache::cache::KAdmissionCache;
using cppcache::cache::LfuCache;
using cppcache::cache::LruCache;
using cppcache::cache::LruKCache;

namespace {

using Policy = ICachePolicy<int, std::string>;

constexpr int kAdmissionThreshold = 2;

// LFU-Aging halves frequencies once the average frequency per cached entry
// exceeds this value, so stale hot keys eventually lose their lead.
constexpr int kAgingThreshold = 10;

struct NamedPolicy {
  std::string name;
  Policy *policy;
};

struct Result {
  std::string name;
  std::uint64_t hits = 0;
  std::uint64_t gets = 0;
};

// One scenario-specific step: which key is touched and whether it is a put.
struct Operation {
  int key;
  bool isPut;
};

// All policies share the same main capacity. Each K variant has a history
// sized to the scenario's key space so history eviction cannot affect scores.
class PolicySet {
public:
  PolicySet(int capacity, int historyCapacity)
      : lru_(capacity), lfu_(capacity), arc_(capacity),
        lruK_(capacity, historyCapacity, kAdmissionThreshold),
        lfuK_(capacity, historyCapacity, kAdmissionThreshold),
        arcK_(capacity, historyCapacity, kAdmissionThreshold),
        lfuAging_(capacity, kAgingThreshold) {}

  std::array<NamedPolicy, 7> policies() {
    return {{{"LRU", &lru_},
             {"LFU", &lfu_},
             {"ARC", &arc_},
             {"LRU-K", &lruK_},
             {"LFU-K", &lfuK_},
             {"ARC-K", &arcK_},
             {"LFU-Aging", &lfuAging_}}};
  }

private:
  LruCache<int, std::string> lru_;
  LfuCache<int, std::string> lfu_;
  ArcCache<int, std::string> arc_;
  LruKCache<int, std::string> lruK_;
  KAdmissionCache<int, std::string, LfuCache<int, std::string>> lfuK_;
  KAdmissionCache<int, std::string, ArcCache<int, std::string>> arcK_;
  LfuCache<int, std::string> lfuAging_;
};

class Rng {
public:
  explicit Rng(std::uint32_t seed) : gen_(seed) {}

  // Uniform in [0, 99]; used for percentage decisions.
  int percent() { return uniformInt(0, 99); }

  // Uniform in [lo, hi], both inclusive.
  int uniformInt(int lo, int hi) {
    std::uniform_int_distribution<int> dist(lo, hi);
    return dist(gen_);
  }

private:
  std::mt19937 gen_;
};

// Parameters shared by every scenario.
struct ScenarioConfig {
  const char *title;
  int capacity;
  int historyCapacity;
  int warmUpKeys;
  int operations;
  std::uint32_t seed;
};

void printResults(const ScenarioConfig &config,
                  const std::vector<Result> &results) {
  std::cout << "=== " << config.title << " ===\n";
  std::cout << "Cache capacity: " << config.capacity << "\n";

  for (const Result &result : results) {
    const double hitRate = 100.0 * static_cast<double>(result.hits) /
                           static_cast<double>(result.gets);
    std::cout << result.name << " - hit rate: " << std::fixed
              << std::setprecision(2) << hitRate << "% (" << result.hits << "/"
              << result.gets << ")\n";
  }
  std::cout << "\n";
}

// Replays the scenario against every policy with an identical random stream.
// Each policy is first warmed up with keys [0, warmUpKeys), then runs
// `operations` steps. `makeNextOperation` is called once per policy and
// returns a callable `Operation(Rng &, int op)`, so per-policy state (such as a
// scan cursor) restarts from scratch. The callable must draw from the Rng in a
// fixed order: whether the step is a put first, then the key.
template <typename MakeNextOperation>
void runScenario(const ScenarioConfig &config, MakeNextOperation makeNextOp) {
  PolicySet set(config.capacity, config.historyCapacity);
  std::vector<Result> results;

  for (const NamedPolicy &entry : set.policies()) {
    Rng rng(config.seed);
    Result result{entry.name};
    auto nextOp = makeNextOp();

    for (int key = 0; key < config.warmUpKeys; ++key) {
      entry.policy->put(key, "value" + std::to_string(key));
    }

    for (int op = 0; op < config.operations; ++op) {
      const Operation step = nextOp(rng, op);
      if (step.isPut) {
        entry.policy->put(step.key, "value" + std::to_string(step.key));
      } else {
        std::string value;
        ++result.gets;
        if (entry.policy->get(step.key, value)) {
          ++result.hits;
        }
      }
    }
    CAPTURE(entry.name);
    REQUIRE(result.gets > 0);
    if (!results.empty())
      REQUIRE(result.gets == results.front().gets);
    results.push_back(result);
  }

  printResults(config, results);
}

} // namespace

// 70% of accesses go to a small hot set, 30% to a large cold set; 30% puts.
TEST_CASE("Cache hit rate: hot keys", "[benchmark][cache]") {
  constexpr int kHotKeys = 20;
  constexpr int kColdKeys = 5000;
  constexpr int kPutPercent = 30;
  constexpr int kHotPercent = 70;

  const ScenarioConfig config{
      .title = "Hot keys",
      .capacity = 20,
      .historyCapacity = kHotKeys + kColdKeys,
      .warmUpKeys = kHotKeys,
      .operations = 500000,
      .seed = 0xCACE0001u,
  };

  runScenario(config, [] {
    return [](Rng &rng, int) {
      const bool isPut = rng.percent() < kPutPercent;
      const int key = rng.percent() < kHotPercent
                          ? rng.uniformInt(0, kHotKeys - 1)
                          : kHotKeys + rng.uniformInt(0, kColdKeys - 1);
      return Operation{key, isPut};
    };
  });
}

// Cyclic scan over a loop larger than the cache, mixed with random jumps
// inside the loop and accesses outside it; 20% puts.
TEST_CASE("Cache hit rate: loop scan", "[benchmark][cache]") {
  constexpr int kLoopSize = 500;
  constexpr int kPutPercent = 20;

  const ScenarioConfig config{
      .title = "Loop scan",
      .capacity = 50,
      .historyCapacity = kLoopSize * 2,
      .warmUpKeys = kLoopSize / 5,
      .operations = 200000,
      .seed = 0xCACE0002u,
  };

  runScenario(config, [] {
    return [cursor = 0](Rng &rng, int op) mutable {
      const bool isPut = rng.percent() < kPutPercent;
      int key;
      const int slot = op % 100;
      if (slot < 60) { // sequential scan
        key = cursor;
        cursor = (cursor + 1) % kLoopSize;
      } else if (slot < 90) { // random jump inside the loop
        key = rng.uniformInt(0, kLoopSize - 1);
      } else { // outside the loop
        key = kLoopSize + rng.uniformInt(0, kLoopSize - 1);
      }
      return Operation{key, isPut};
    };
  });
}

// Five equal phases with different access patterns and put ratios.
TEST_CASE("Cache hit rate: workload shift", "[benchmark][cache]") {
  constexpr int kOperations = 80000;
  constexpr int kPhaseLength = kOperations / 5;
  constexpr int kLocalityStride = 800;
  static constexpr std::array<int, 5> kPutPercentByPhase = {15, 30, 10, 25, 20};

  const ScenarioConfig config{
      .title = "Workload shift",
      .capacity = 30,
      .historyCapacity = 500,
      .warmUpKeys = 30,
      .operations = kOperations,
      .seed = 0xCACE0003u,
  };

  runScenario(config, [] {
    return [](Rng &rng, int op) {
      const int phase = op / kPhaseLength;
      const bool isPut = rng.percent() < kPutPercentByPhase[phase];

      int key;
      switch (phase) {
      case 0: // tiny hot set
        key = rng.uniformInt(0, 4);
        break;
      case 1: // wide random range
        key = rng.uniformInt(0, 399);
        break;
      case 2: // sequential scan
        key = (op - kPhaseLength * 2) % 100;
        break;
      case 3: { // random within one of five rotating 15-key regions
        const int region = (op / kLocalityStride) % 5;
        key = region * 15 + rng.uniformInt(0, 14);
        break;
      }
      default: { // mix of hot, medium and wide ranges
        const int r = rng.percent();
        if (r < 40) {
          key = rng.uniformInt(0, 4);
        } else if (r < 70) {
          key = rng.uniformInt(5, 49);
        } else {
          key = rng.uniformInt(50, 399);
        }
        break;
      }
      }
      return Operation{key, isPut};
    };
  });
}
