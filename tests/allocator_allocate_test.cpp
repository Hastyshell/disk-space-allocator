#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <expected>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

using disk_space::AllocationError;
using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using Access = disk_space::AllocatorTestAccess;

constexpr std::uint64_t blocks_per_l2_region = 131072;
constexpr std::uint64_t kib = 1024;
constexpr std::uint64_t mib = 1024 * kib;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

Extent require_extent(std::expected<Extent, AllocationError> result, const std::string& what) {
  require(result.has_value(), what + ": allocation failed");
  return *result;
}

void require_error(std::expected<Extent, AllocationError> result, AllocationError expected,
                   const std::string& what) {
  require(!result.has_value(), what + ": expected failure, got offset " +
                                   (result ? std::to_string(result->offset_bytes) : ""));
  require(result.error() == expected, what + ": wrong error kind");
}

bool same_snapshot(const disk_space::Snapshot& a, const disk_space::Snapshot& b) {
  return a.capacity_bytes == b.capacity_bytes && a.used_bytes == b.used_bytes &&
         a.live_allocations == b.live_allocations &&
         a.successful_allocations == b.successful_allocations &&
         a.successful_releases == b.successful_releases &&
         a.total_allocated_bytes == b.total_allocated_bytes &&
         a.total_released_bytes == b.total_released_bytes;
}

// L1/L2 after an allocation must equal a full rebuild from the same L0.
void require_summaries_match_l0(const Allocator& allocator, std::uint64_t blocks,
                                const std::string& what) {
  Allocator rebuilt(blocks * block_size_bytes);
  Access::set_l0(rebuilt, Access::l0(allocator));
  require(Access::l1(rebuilt) == Access::l1(allocator), what + ": stale L1 summary");
  require(Access::l2(rebuilt) == Access::l2(allocator), what + ": stale L2 summary");
}

// ---- Public-contract cases -------------------------------------------------

void invalid_sizes_change_nothing() {
  Allocator allocator(16 * mib);
  const auto before = allocator.snapshot();
  for (const std::uint64_t size :
       {std::uint64_t{0}, std::uint64_t{1}, block_size_bytes - 1, block_size_bytes + 1,
        4 * mib + block_size_bytes, std::numeric_limits<std::uint64_t>::max()}) {
    require_error(allocator.allocate(size), AllocationError::invalid_size,
                  "size " + std::to_string(size));
  }
  require(same_snapshot(before, allocator.snapshot()), "invalid request changed the snapshot");
}

void sequential_first_fit_and_accounting() {
  Allocator allocator;  // 1 TiB
  const auto a = require_extent(allocator.allocate(4 * kib), "first");
  const auto b = require_extent(allocator.allocate(8 * kib), "second");
  const auto c = require_extent(allocator.allocate(4 * mib), "third");
  require(a.offset_bytes == 0 && a.size_bytes == 4 * kib, "first extent wrong");
  require(b.offset_bytes == 4 * kib && b.size_bytes == 8 * kib, "second extent wrong");
  require(c.offset_bytes == 12 * kib && c.size_bytes == 4 * mib, "third extent wrong");

  const auto state = allocator.snapshot();
  require(state.used_bytes == 4 * mib + 12 * kib, "used bytes wrong");
  require(state.successful_allocations == 3 && state.live_allocations == 3, "counts wrong");
  require(state.total_allocated_bytes == state.used_bytes, "lifetime total wrong");
}

void fills_exactly_then_reports_full() {
  Allocator allocator(70 * block_size_bytes);
  require(require_extent(allocator.allocate(64 * block_size_bytes), "64 blocks").offset_bytes == 0,
          "64 blocks not at 0");
  require(require_extent(allocator.allocate(6 * block_size_bytes), "6 blocks").offset_bytes ==
              64 * block_size_bytes,
          "6 blocks not after the first extent");
  require(allocator.snapshot().used_bytes == allocator.snapshot().capacity_bytes,
          "capacity not fully used");
  require_error(allocator.allocate(block_size_bytes), AllocationError::no_contiguous_space,
                "allocation on a full allocator");
}

void failed_request_changes_nothing() {
  Allocator allocator(10 * block_size_bytes);
  (void)require_extent(allocator.allocate(8 * block_size_bytes), "8 blocks");
  const auto before = allocator.snapshot();
  const auto l0_before = Access::l0(allocator);
  require_error(allocator.allocate(3 * block_size_bytes), AllocationError::no_contiguous_space,
                "3 blocks into 2 free");
  require(same_snapshot(before, allocator.snapshot()), "failure changed the snapshot");
  require(Access::l0(allocator) == l0_before, "failure changed L0");
  require(require_extent(allocator.allocate(2 * block_size_bytes), "2 blocks").offset_bytes ==
              8 * block_size_bytes,
          "remaining 2 blocks not reusable after the failure");
}

// ---- Commit touches several summaries --------------------------------------

void allocate_from(std::uint64_t blocks, std::uint64_t used_prefix, std::uint64_t request_blocks,
                   const std::string& what) {
  Allocator allocator(blocks * block_size_bytes);
  std::vector<std::uint64_t> l0((blocks + 63) / 64, 0);
  for (std::uint64_t block = used_prefix; block < blocks; ++block) {
    l0[block / 64] |= std::uint64_t{1} << (block % 64);
  }
  Access::set_l0(allocator, std::move(l0));

  const auto extent = require_extent(allocator.allocate(request_blocks * block_size_bytes), what);
  require(extent.offset_bytes == used_prefix * block_size_bytes, what + ": wrong offset");
  require_summaries_match_l0(allocator, blocks, what);
}

void commit_updates_every_touched_summary() {
  // [511, 1535): first group's last block, all of group 1, most of group 2.
  allocate_from(4096, 511, 1024, "three L1 groups");
  // [131071, 132095): crosses from L2 region 0 into region 1.
  allocate_from(2 * blocks_per_l2_region, blocks_per_l2_region - 1, 1024, "two L2 regions");
  // Exactly one whole group: its L1 entry goes from 11 to 00.
  allocate_from(4096, 512, 512, "one whole group");
  // Exactly one word, then exactly 64 bits from a word boundary (full-word mask).
  allocate_from(4096, 64, 64, "one whole word");
  // Ends exactly at capacity, inside a partial final word.
  allocate_from(4096 + 70, 4096 + 60, 10, "ends at capacity");
}

// ---- Randomized: compare against an independent model ----------------------

void random_allocations_match_model() {
  constexpr std::uint64_t seed = 20261105;
  constexpr std::uint64_t blocks = 2 * blocks_per_l2_region + 700;
  constexpr int pattern_count = 10;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> run_length(1, 1600);
  std::uniform_int_distribution<std::uint64_t> request_blocks(1, 1024);

  for (int pattern = 0; pattern < pattern_count; ++pattern) {
    const auto where = "seed " + std::to_string(seed) + " pattern " + std::to_string(pattern);

    // Random starting layout: alternating used/free runs.
    std::vector<bool> free_blocks(blocks, false);
    bool free = true;
    for (std::uint64_t block = 0; block < blocks;) {
      const auto end = std::min(block + run_length(rng), blocks);
      std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(block),
                free_blocks.begin() + static_cast<std::ptrdiff_t>(end), free);
      block = end;
      free = !free;
    }
    std::vector<std::uint64_t> l0((blocks + 63) / 64, 0);
    for (std::uint64_t block = 0; block < blocks; ++block) {
      if (free_blocks[block]) {
        l0[block / 64] |= std::uint64_t{1} << (block % 64);
      }
    }
    Allocator allocator(blocks * block_size_bytes);
    Access::set_l0(allocator, std::move(l0));

    // Allocate until the first failure; every answer must match the model's first fit.
    for (int step = 0;; ++step) {
      const auto n = request_blocks(rng);
      std::optional<std::uint64_t> expected;
      for (std::uint64_t start = 0, length = 0, block = 0; block < blocks; ++block) {
        length = free_blocks[block] ? length + 1 : 0;
        if (length == 1) {
          start = block;
        }
        if (length == n) {
          expected = start;
          break;
        }
      }

      const auto result = allocator.allocate(n * block_size_bytes);
      const auto at = where + " step " + std::to_string(step) + " need " + std::to_string(n);
      if (!expected) {
        require_error(result, AllocationError::no_contiguous_space, at);
        break;
      }
      const auto extent = require_extent(result, at);
      require(extent.offset_bytes == *expected * block_size_bytes, at + ": not the first fit");
      require(extent.size_bytes == n * block_size_bytes, at + ": wrong size");
      std::fill_n(free_blocks.begin() + static_cast<std::ptrdiff_t>(*expected), n, false);
      require_summaries_match_l0(allocator, blocks, at);
    }
  }
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"invalid sizes change nothing", invalid_sizes_change_nothing},
      {"sequential first fit and accounting", sequential_first_fit_and_accounting},
      {"fills exactly then reports full", fills_exactly_then_reports_full},
      {"failed request changes nothing", failed_request_changes_nothing},
      {"commit updates every touched summary", commit_updates_every_touched_summary},
      {"random allocations match model", random_allocations_match_model},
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
