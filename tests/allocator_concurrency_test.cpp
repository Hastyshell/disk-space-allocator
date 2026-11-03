#include <atomic>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using Access = disk_space::AllocatorTestAccess;

constexpr std::uint64_t blocks = 64 * 512 + 37;  // small enough that threads hit "full"
constexpr int thread_count = 8;
constexpr int steps_per_thread = 4000;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct Outcome {
  std::uint64_t allocations = 0;
  std::uint64_t releases = 0;
  std::uint64_t full = 0;
  std::string error;  // first contract violation this thread saw
  std::vector<Extent> live;
};

// Ownership map, independent of the allocator: owner[b] is 0 or the thread that
// holds block b. Claiming with compare_exchange detects any overlap between threads.
class Owners {
 public:
  explicit Owners(std::uint64_t count) : owner_(std::make_unique<std::atomic<int>[]>(count)) {}

  bool claim(Extent extent, int thread) {
    for (auto b = first(extent); b < end(extent); ++b) {
      int expected = 0;
      if (!owner_[b].compare_exchange_strong(expected, thread)) {
        return false;
      }
    }
    return true;
  }

  bool give_back(Extent extent, int thread) {
    for (auto b = first(extent); b < end(extent); ++b) {
      int expected = thread;
      if (!owner_[b].compare_exchange_strong(expected, 0)) {
        return false;
      }
    }
    return true;
  }

 private:
  static std::uint64_t first(Extent e) { return e.offset_bytes / block_size_bytes; }
  static std::uint64_t end(Extent e) { return first(e) + e.size_bytes / block_size_bytes; }
  std::unique_ptr<std::atomic<int>[]> owner_;
};

void worker(Allocator& allocator, Owners& owners, int thread, Outcome& out) {
  std::mt19937_64 rng(1000 + static_cast<std::uint64_t>(thread));
  std::uniform_int_distribution<std::uint64_t> size(1, 1024);
  std::bernoulli_distribution release(0.45);
  for (int step = 0; step < steps_per_thread && out.error.empty(); ++step) {
    if (!out.live.empty() && release(rng)) {
      const auto index = std::uniform_int_distribution<std::size_t>(0, out.live.size() - 1)(rng);
      const auto extent = out.live[index];
      out.live[index] = out.live.back();
      out.live.pop_back();
      // Give the blocks back before the allocator may hand them to someone else.
      if (!owners.give_back(extent, thread)) {
        out.error = "ownership map lost a block";
      } else if (!allocator.release(extent)) {
        out.error = "release of an owned extent failed";
      } else {
        ++out.releases;
      }
      continue;
    }
    const auto result = allocator.allocate(size(rng) * block_size_bytes);
    if (!result) {
      if (result.error() != disk_space::AllocationError::no_contiguous_space) {
        out.error = "unexpected allocation error";
      }
      ++out.full;
      continue;
    }
    if (!owners.claim(*result, thread)) {
      out.error = "two threads were given the same block";
    }
    out.live.push_back(*result);
    ++out.allocations;
  }
}

void concurrent_operations_never_overlap() {
  Allocator allocator(blocks * block_size_bytes);
  Owners owners(blocks);
  std::vector<Outcome> outcomes(thread_count);
  std::atomic<bool> done{false};
  std::string reader_error;

  // A concurrent reader: every snapshot must be internally consistent.
  std::thread reader([&] {
    while (!done.load()) {
      const auto s = allocator.snapshot();
      if (s.used_bytes > s.capacity_bytes ||
          s.used_bytes != s.total_allocated_bytes - s.total_released_bytes ||
          s.live_allocations != s.successful_allocations - s.successful_releases) {
        reader_error = "inconsistent snapshot";
        return;
      }
    }
  });
  std::vector<std::thread> workers;
  for (int t = 0; t < thread_count; ++t) {
    workers.emplace_back(worker, std::ref(allocator), std::ref(owners), t + 1,
                         std::ref(outcomes[static_cast<std::size_t>(t)]));
  }
  for (auto& w : workers) {
    w.join();
  }
  done = true;
  reader.join();

  require(reader_error.empty(), reader_error);
  std::uint64_t allocations = 0;
  std::uint64_t releases = 0;
  std::uint64_t full = 0;
  for (const auto& out : outcomes) {
    require(out.error.empty(), out.error);
    allocations += out.allocations;
    releases += out.releases;
    full += out.full;
  }
  const auto mid = allocator.snapshot();
  require(mid.successful_allocations == allocations && mid.successful_releases == releases,
          "operation counts differ from what the threads observed");
  require(full > 0, "workload never hit a full allocator; contention case untested");

  for (auto& out : outcomes) {
    for (const auto& extent : out.live) {
      require(allocator.release(extent).has_value(), "final release failed");
    }
  }
  const auto end = allocator.snapshot();
  require(end.used_bytes == 0 && end.live_allocations == 0, "space left after releasing all");
  require(allocator.largest_free_extent_bytes() == blocks * block_size_bytes,
          "free space not merged back into one run");

  // Every summary must equal a rebuild from L0 after the concurrent history.
  Allocator rebuilt(blocks * block_size_bytes);
  Access::set_l0(rebuilt, Access::l0(allocator));
  require(Access::l1(rebuilt) == Access::l1(allocator), "stale L1 after concurrent use");
  require(Access::l2(rebuilt) == Access::l2(allocator), "stale L2 after concurrent use");
  for (std::size_t g = 0; g < Access::group_count(allocator); ++g) {
    for (std::size_t c = 0; c < 112; ++c) {
      require(
          Access::group_has_class(allocator, c, g) == Access::group_classes(allocator, g).test(c),
          "stale class index after concurrent use");
    }
  }
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"concurrent operations never overlap", concurrent_operations_never_overlap},
  };
  for (const auto& [name, run] : cases) {
    try {
      run();
      std::cout << "PASS: " << name << '\n';
    } catch (const std::exception& error) {
      std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
      return 1;
    }
  }
}
