#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <disk_space/sharded_allocator.hpp>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "workload.hpp"

namespace {

using disk_space::AllocationError;
using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using disk_space::ShardedAllocator;
using disk_space::workload::Record;
using disk_space::workload::run_until_full;

constexpr std::uint64_t mib = 1024 * 1024;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool rejected(std::uint64_t capacity, std::size_t shards) {
  try {
    ShardedAllocator allocator(capacity, shards);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

void construction_is_validated() {
  require(rejected(0, 4), "zero capacity accepted");
  require(rejected(block_size_bytes + 1, 1), "unaligned capacity accepted");
  require(rejected(disk_space::default_capacity_bytes + block_size_bytes, 4), "too large accepted");
  require(rejected(64 * mib, 0), "zero shards accepted");
  require(rejected(3 * block_size_bytes, 4), "more shards than blocks accepted");
  ShardedAllocator one_block_each(4 * block_size_bytes, 4);
  require(one_block_each.shard_count() == 4, "shard count not kept");
  require(one_block_each.snapshot().capacity_bytes == 4 * block_size_bytes, "capacity wrong");
}

// 10 blocks in 3 shards: [0, 4), [4, 8), [8, 10). Uneven tails must work.
void extents_stay_inside_shards() {
  ShardedAllocator allocator(10 * block_size_bytes, 3);
  require(allocator.shard_bytes() == 4 * block_size_bytes, "shard size should round up");
  std::vector<Extent> live;
  for (int i = 0; i < 5; ++i) {
    const auto extent = allocator.allocate(2 * block_size_bytes);
    require(extent.has_value(), "2-block allocation " + std::to_string(i) + " failed");
    const auto shard = extent->offset_bytes / allocator.shard_bytes();
    const auto last = (extent->offset_bytes + extent->size_bytes - 1) / allocator.shard_bytes();
    require(shard == last, "extent crosses a shard boundary");
    live.push_back(*extent);
  }
  require(allocator.snapshot().used_bytes == 10 * block_size_bytes, "all 10 blocks should be used");
  require(!allocator.allocate(block_size_bytes), "allocation succeeded on a full allocator");
  for (const auto& extent : live) {
    require(allocator.release(extent).has_value(), "release failed");
  }
  require(allocator.snapshot().used_bytes == 0, "space left after releasing everything");
}

// Two 4-block shards. Each is filled as [1 block][3 blocks] (the first shard
// tried fills up, then the other), whichever shard is the caller's home.
// Releasing both 3-block extents leaves 6 free blocks but at most 3 contiguous in
// any shard, so a 4-block request must fail; freeing a 1-block neighbor fixes it.
void full_means_every_shard_fails() {
  ShardedAllocator allocator(8 * block_size_bytes, 2);
  std::vector<Extent> ones;
  std::vector<Extent> threes;
  for (int shard = 0; shard < 2; ++shard) {
    const auto one = allocator.allocate(block_size_bytes);
    const auto three = allocator.allocate(3 * block_size_bytes);
    require(one && three, "setup allocations failed");
    require(three->offset_bytes == one->offset_bytes + block_size_bytes,
            "3-block extent should follow the 1-block one in the same shard");
    ones.push_back(*one);
    threes.push_back(*three);
  }
  require(ones[0].offset_bytes / allocator.shard_bytes() !=
              ones[1].offset_bytes / allocator.shard_bytes(),
          "the two pairs should land in different shards");
  for (const auto& e : threes) {
    require(allocator.release(e).has_value(), "release a 3-block extent");
  }
  require(allocator.snapshot().used_bytes == 2 * block_size_bytes, "6 blocks should be free");
  require(allocator.largest_free_extent_bytes() == 3 * block_size_bytes, "largest should be 3");
  const auto too_big = allocator.allocate(4 * block_size_bytes);
  require(!too_big && too_big.error() == AllocationError::no_contiguous_space,
          "4 blocks must fail when no shard has 4 contiguous free blocks");
  require(allocator.release(ones[1]).has_value(), "release a 1-block extent");
  require(allocator.largest_free_extent_bytes() == 4 * block_size_bytes, "largest should be 4");
  require(allocator.allocate(4 * block_size_bytes).has_value(), "4 blocks now fit");
}

// Two 8-block shards filled with 1-block extents, then holes opened: a 5-block hole
// in one shard and a 3-block hole in the other. Good fit across shards puts a 3-block
// request in the 3-block hole and a 5-block request in the 5-block hole, whichever
// shard is the caller's home. Both mirror layouts are checked, so a home-first
// choice fails one of them.
void shard_choice_follows_size_class() {
  for (const bool five_in_shard_zero : {true, false}) {
    ShardedAllocator allocator(16 * block_size_bytes, 2);
    std::vector<Extent> blocks;
    for (int i = 0; i < 16; ++i) {
      const auto e = allocator.allocate(block_size_bytes);
      require(e.has_value(), "setup: fill failed");
      blocks.push_back(*e);
    }
    std::sort(blocks.begin(), blocks.end(),
              [](Extent a, Extent b) { return a.offset_bytes < b.offset_bytes; });
    const std::uint64_t five_base = five_in_shard_zero ? 0 : 8;
    const std::uint64_t three_base = five_in_shard_zero ? 8 : 0;
    for (std::uint64_t b = 1; b < 6; ++b) {
      require(allocator.release(blocks[five_base + b]).has_value(), "open 5-block hole");
    }
    for (std::uint64_t b = 2; b < 5; ++b) {
      require(allocator.release(blocks[three_base + b]).has_value(), "open 3-block hole");
    }
    const auto three = allocator.allocate(3 * block_size_bytes);
    require(three && three->offset_bytes == (three_base + 2) * block_size_bytes,
            "3 blocks should take the exact 3-block hole");
    const auto five = allocator.allocate(5 * block_size_bytes);
    require(five && five->offset_bytes == (five_base + 1) * block_size_bytes,
            "5 blocks should take the 5-block hole");
  }
}

void invalid_input_is_rejected() {
  ShardedAllocator allocator(8 * block_size_bytes, 2);
  require(!allocator.allocate(0) && allocator.allocate(0).error() == AllocationError::invalid_size,
          "zero size not rejected");
  require(!allocator.allocate(4 * mib + block_size_bytes), "oversize not rejected");
  const auto live = allocator.allocate(4 * block_size_bytes);  // fills one shard
  require(live.has_value(), "setup");
  const auto max = std::numeric_limits<std::uint64_t>::max();
  const std::vector<Extent> bad{
      {0, 0},
      {1, block_size_bytes},
      {8 * block_size_bytes, block_size_bytes},                         // at capacity
      {max - block_size_bytes + 1, block_size_bytes},                   // overflow
      {3 * block_size_bytes, 2 * block_size_bytes},                     // crosses the shard edge
      {live->offset_bytes ^ (4 * block_size_bytes), block_size_bytes},  // free block, other shard
  };
  for (const auto& extent : bad) {
    require(!allocator.release(extent),
            "bad extent accepted at offset " + std::to_string(extent.offset_bytes));
  }
  require(allocator.snapshot().used_bytes == 4 * block_size_bytes, "rejection changed state");
}

// With one shard, the sharded allocator is the plain allocator: identical runs.
void one_shard_equals_allocator() {
  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    Allocator plain(64 * mib);
    ShardedAllocator sharded(64 * mib, 1);
    std::vector<Record> plain_live;
    std::vector<Record> sharded_live;
    const auto a = run_until_full(plain, scenario, 1, plain_live);
    const auto b = run_until_full(sharded, scenario, 1, sharded_live);
    require(a.at_full.used_bytes == b.at_full.used_bytes &&
                a.at_full.total_allocated_bytes == b.at_full.total_allocated_bytes &&
                a.failed_request_bytes == b.failed_request_bytes &&
                plain_live.size() == sharded_live.size(),
            scenario.name + ": one shard differs from the plain allocator");
    for (std::size_t i = 0; i < plain_live.size(); ++i) {
      require(plain_live[i].first_block == sharded_live[i].first_block,
              scenario.name + ": placement differs");
    }
  }
}

// Runs to the first failure with many shards: the failure must be genuine
// (larger than every shard's largest free run) and the records exact.
void sharded_runs_fill_genuinely() {
  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    ShardedAllocator allocator(256 * mib, 16);
    std::vector<Record> live;
    const auto result = run_until_full(allocator, scenario, 3, live);
    require(result.failed_request_bytes > result.largest_free_extent_bytes,
            scenario.name + ": failed although some shard could fit the request");
    for (const auto& record : live) {
      require(allocator
                  .release({record.first_block * block_size_bytes,
                            record.block_count * block_size_bytes})
                  .has_value(),
              scenario.name + ": a record did not release");
    }
    require(allocator.snapshot().used_bytes == 0, scenario.name + ": space left over");
  }
}

// Threads share the allocator; an atomic ownership map catches any block that is
// handed to two threads at once.
void concurrent_use_never_overlaps() {
  constexpr std::uint64_t blocks = 64 * 512;
  constexpr int threads = 8;
  ShardedAllocator allocator(blocks * block_size_bytes, 4);
  auto owner = std::make_unique<std::atomic<int>[]>(blocks);
  std::vector<std::string> errors(threads);
  std::vector<std::vector<Extent>> live(threads);
  std::vector<std::thread> workers;
  for (int t = 0; t < threads; ++t) {
    workers.emplace_back([&, t] {
      std::mt19937_64 rng(77 + static_cast<std::uint64_t>(t));
      std::uniform_int_distribution<std::uint64_t> size(1, 1024);
      std::bernoulli_distribution release(0.45);
      auto& mine = live[static_cast<std::size_t>(t)];
      auto& error = errors[static_cast<std::size_t>(t)];
      for (int step = 0; step < 4000 && error.empty(); ++step) {
        if (!mine.empty() && release(rng)) {
          const auto index = std::uniform_int_distribution<std::size_t>(0, mine.size() - 1)(rng);
          const auto e = mine[index];
          mine[index] = mine.back();
          mine.pop_back();
          for (auto b = e.offset_bytes / block_size_bytes;
               b < (e.offset_bytes + e.size_bytes) / block_size_bytes; ++b) {
            int expected = t + 1;
            if (!owner[b].compare_exchange_strong(expected, 0)) {
              error = "ownership map lost a block";
            }
          }
          if (!allocator.release(e)) {
            error = "release of an owned extent failed";
          }
        } else if (const auto e = allocator.allocate(size(rng) * block_size_bytes)) {
          for (auto b = e->offset_bytes / block_size_bytes;
               b < (e->offset_bytes + e->size_bytes) / block_size_bytes; ++b) {
            int expected = 0;
            if (!owner[b].compare_exchange_strong(expected, t + 1)) {
              error = "two threads were given the same block";
            }
          }
          mine.push_back(*e);
        }
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  for (const auto& error : errors) {
    require(error.empty(), error);
  }
  for (const auto& mine : live) {
    for (const auto& e : mine) {
      require(allocator.release(e).has_value(), "final release failed");
    }
  }
  require(allocator.snapshot().used_bytes == 0, "space left after concurrent use");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"construction is validated", construction_is_validated},
      {"extents stay inside shards", extents_stay_inside_shards},
      {"full means every shard fails", full_means_every_shard_fails},
      {"shard choice follows size class", shard_choice_follows_size_class},
      {"invalid input is rejected", invalid_input_is_rejected},
      {"one shard equals allocator", one_shard_equals_allocator},
      {"sharded runs fill genuinely", sharded_runs_fill_genuinely},
      {"concurrent use never overlaps", concurrent_use_never_overlaps},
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
