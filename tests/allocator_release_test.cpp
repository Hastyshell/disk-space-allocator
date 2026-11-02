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
#include "model.hpp"

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using disk_space::ReleaseError;
using Access = disk_space::AllocatorTestAccess;

constexpr std::uint64_t blocks_per_l2_region = 131072;
constexpr std::uint64_t mib = 1024 * 1024;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

Extent allocate_blocks(Allocator& allocator, std::uint64_t blocks, const std::string& what) {
  const auto result = allocator.allocate(blocks * block_size_bytes);
  require(result.has_value(), what + ": allocation failed");
  return *result;
}

void release_ok(Allocator& allocator, Extent extent, const std::string& what) {
  require(allocator.release(extent).has_value(), what + ": release failed");
}

void release_rejected(Allocator& allocator, Extent extent, const std::string& what) {
  const auto result = allocator.release(extent);
  require(!result.has_value(), what + ": release unexpectedly succeeded");
  require(result.error() == ReleaseError::invalid_extent, what + ": wrong error kind");
}

bool same_snapshot(const disk_space::Snapshot& a, const disk_space::Snapshot& b) {
  return a.used_bytes == b.used_bytes && a.live_allocations == b.live_allocations &&
         a.successful_allocations == b.successful_allocations &&
         a.successful_releases == b.successful_releases &&
         a.total_allocated_bytes == b.total_allocated_bytes &&
         a.total_released_bytes == b.total_released_bytes;
}

void require_summaries_match_l0(const Allocator& allocator, std::uint64_t blocks,
                                const std::string& what) {
  Allocator rebuilt(blocks * block_size_bytes);
  Access::set_l0(rebuilt, Access::l0(allocator));
  require(Access::l1(rebuilt) == Access::l1(allocator), what + ": stale L1 summary");
  require(Access::l2(rebuilt) == Access::l2(allocator), what + ": stale L2 summary");
}

// ---- Public-contract cases -------------------------------------------------

void release_makes_space_reusable() {
  // 5 blocks: a = [0, 1), b = [1, 3), c = [3, 4); block 4 stays free.
  Allocator allocator(5 * block_size_bytes);
  const auto a = allocate_blocks(allocator, 1, "a");
  const auto b = allocate_blocks(allocator, 2, "b");
  const auto c = allocate_blocks(allocator, 1, "c");
  release_ok(allocator, b, "b");

  const auto state = allocator.snapshot();
  require(state.used_bytes == a.size_bytes + c.size_bytes, "used bytes after release wrong");
  require(state.successful_releases == 1 && state.live_allocations == 2, "counts wrong");
  require(state.total_released_bytes == b.size_bytes, "released total wrong");
  require(state.total_allocated_bytes == a.size_bytes + b.size_bytes + c.size_bytes,
          "release must not reduce the lifetime allocated total");

  // Next fit continues after the last allocation, so d takes block 4, not the hole...
  const auto d = allocate_blocks(allocator, 1, "d");
  require(d.offset_bytes == 4 * block_size_bytes, "next fit should continue after c");
  // ...then the cursor wraps to 0 and the released hole is reused.
  const auto e = allocate_blocks(allocator, 2, "e");
  require(e.offset_bytes == b.offset_bytes, "released hole not reused after wrapping");
  require(allocator.snapshot().used_bytes == allocator.snapshot().capacity_bytes, "not full");
}

void release_everything_restores_initial_state() {
  constexpr std::uint64_t blocks = 4096 + 70;
  Allocator fresh(blocks * block_size_bytes);
  Allocator allocator(blocks * block_size_bytes);
  std::vector<Extent> extents;
  for (const std::uint64_t n : {511, 1024, 1, 64, 1024, 1024, 448, 70}) {
    extents.push_back(allocate_blocks(allocator, n, "fill " + std::to_string(n)));
  }
  require(allocator.snapshot().used_bytes == allocator.snapshot().capacity_bytes,
          "setup should fill the allocator exactly");
  for (const auto& extent : extents) {
    release_ok(allocator, extent, "drain");
  }
  require(Access::l0(allocator) == Access::l0(fresh), "L0 not restored");
  require(Access::l1(allocator) == Access::l1(fresh), "L1 not restored");
  require(Access::l2(allocator) == Access::l2(fresh), "L2 not restored");
  require(allocator.snapshot().used_bytes == 0, "used bytes not zero");
}

void release_across_l2_regions_restores_summaries() {
  constexpr std::uint64_t blocks = 2 * blocks_per_l2_region;
  Allocator allocator(blocks * block_size_bytes);
  // Use the prefix up to 1 block before the region boundary.
  std::vector<std::uint64_t> l0(blocks / 64, ~std::uint64_t{0});
  for (std::uint64_t block = 0; block < blocks_per_l2_region - 1; ++block) {
    l0[block / 64] &= ~(std::uint64_t{1} << (block % 64));
  }
  Access::set_l0(allocator, l0);
  const auto l1_before = Access::l1(allocator);
  const auto l2_before = Access::l2(allocator);

  const auto extent = allocate_blocks(allocator, 1024, "cross region");
  release_ok(allocator, extent, "cross region");
  require(Access::l0(allocator) == l0, "L0 not restored");
  require(Access::l1(allocator) == l1_before, "L1 not restored");
  require(Access::l2(allocator) == l2_before, "L2 not restored");
}

void invalid_extents_change_nothing() {
  constexpr std::uint64_t blocks = 2048;
  constexpr auto capacity = blocks * block_size_bytes;
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  Allocator allocator(capacity);
  const auto live = allocate_blocks(allocator, 4, "live");  // blocks [0, 4)
  allocate_blocks(allocator, 1024, "max size");             // blocks [4, 1028)
  allocate_blocks(allocator, 1, "neighbor");                // block 1028
  const auto before = allocator.snapshot();
  const auto l0_before = Access::l0(allocator);

  const std::vector<std::pair<const char*, Extent>> cases{
      {"zero size", {0, 0}},
      {"unaligned size", {0, block_size_bytes + 1}},
      // Every block in [4, 1029) is used, so only the size limit can reject this.
      {"size above 4 MiB", {4 * block_size_bytes, 4 * mib + block_size_bytes}},
      {"unaligned offset", {1, block_size_bytes}},
      {"offset at capacity", {capacity, block_size_bytes}},
      {"range crosses capacity", {capacity - block_size_bytes, 2 * block_size_bytes}},
      // offset + size wraps around to 0 if computed naively.
      {"offset overflow", {max - block_size_bytes + 1, block_size_bytes}},
      {"entirely free range", {1500 * block_size_bytes, block_size_bytes}},
      // Blocks 1027 and 1028 are used, 1029 and 1030 are free.
      {"partly free range", {1027 * block_size_bytes, 4 * block_size_bytes}},
  };
  for (const auto& [name, extent] : cases) {
    release_rejected(allocator, extent, name);
  }
  require(same_snapshot(before, allocator.snapshot()), "rejected release changed the snapshot");
  require(Access::l0(allocator) == l0_before, "rejected release changed L0");

  release_ok(allocator, live, "live extent");
  release_rejected(allocator, live, "double release");
  require(allocator.snapshot().successful_releases == 1, "double release was counted");
}

// ---- Randomized: allocate/release against an independent model -------------

void random_mixed_operations_match_model() {
  constexpr std::uint64_t seed = 20261106;
  constexpr std::uint64_t blocks = 4096 + 70;  // 8 groups plus a partial tail
  constexpr int steps = 20000;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> request_blocks(1, 1024);
  std::bernoulli_distribution do_release(0.4);

  Allocator allocator(blocks * block_size_bytes);
  std::vector<bool> free_blocks(blocks, true);
  std::vector<Extent> live;
  int failures = 0;
  std::uint64_t cursor = 0;  // next-fit position, advanced only by allocations

  for (int step = 0; step < steps; ++step) {
    const auto at = "seed " + std::to_string(seed) + " step " + std::to_string(step);
    if (!live.empty() && do_release(rng)) {
      std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
      const auto index = pick(rng);
      const auto extent = live[index];
      live[index] = live.back();
      live.pop_back();
      release_ok(allocator, extent, at);
      const auto first = extent.offset_bytes / block_size_bytes;
      const auto count = extent.size_bytes / block_size_bytes;
      for (auto block = first; block < first + count; ++block) {
        free_blocks[block] = true;
      }
    } else {
      const auto n = request_blocks(rng);
      const auto expected = model::next_fit(free_blocks, n, cursor);
      const auto result = allocator.allocate(n * block_size_bytes);
      require(result.has_value() == expected.has_value(), at + ": success differs from model");
      if (!result) {
        ++failures;
        continue;
      }
      require(result->offset_bytes == *expected * block_size_bytes, at + ": not the next fit");
      cursor = model::advance(*expected, n, blocks);
      for (auto block = *expected; block < *expected + n; ++block) {
        free_blocks[block] = false;
      }
      live.push_back(*result);
    }
    require_summaries_match_l0(allocator, blocks, at);
  }
  // Guard against a workload that never exercises the full/fragmented case.
  require(failures > 0, "random workload never hit a failed allocation");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"release makes space reusable", release_makes_space_reusable},
      {"release everything restores initial state", release_everything_restores_initial_state},
      {"release across L2 regions restores summaries",
       release_across_l2_regions_restores_summaries},
      {"invalid extents change nothing", invalid_extents_change_nothing},
      {"random mixed operations match model", random_mixed_operations_match_model},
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
