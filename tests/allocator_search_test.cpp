#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"
#include "model.hpp"

namespace {

using Access = disk_space::AllocatorTestAccess;
using Range = std::pair<std::uint64_t, std::uint64_t>;  // [first, end) in blocks

constexpr std::uint64_t blocks_per_l2_region = 131072;  // 512 MiB
constexpr std::uint64_t max_request_blocks = 1024;      // 4 MiB

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string describe(std::optional<std::uint64_t> value) {
  return value ? std::to_string(*value) : "none";
}

// Independent model: one bool per block, true means free.
std::vector<std::uint64_t> pack_l0(const std::vector<bool>& free_blocks) {
  std::vector<std::uint64_t> words((free_blocks.size() + 63) / 64, 0);
  for (std::size_t block = 0; block < free_blocks.size(); ++block) {
    if (free_blocks[block]) {
      words[block / 64] |= std::uint64_t{1} << (block % 64);
    }
  }
  return words;
}

// Brute force: answer[n] is the lowest start of n free blocks, for n in [1, 1024].
std::vector<std::optional<std::uint64_t>> oracle(const std::vector<bool>& free_blocks) {
  std::vector<std::optional<std::uint64_t>> answer(max_request_blocks + 1);
  std::uint64_t block = 0;
  while (block < free_blocks.size()) {
    if (!free_blocks[block]) {
      ++block;
      continue;
    }
    const auto start = block;
    while (block < free_blocks.size() && free_blocks[block]) {
      ++block;
    }
    const auto length = std::min(block - start, max_request_blocks);
    for (std::uint64_t n = 1; n <= length; ++n) {
      if (!answer[n]) {
        answer[n] = start;
      }
    }
  }
  return answer;
}

// Brute force: the length of the longest run of free blocks, uncapped.
std::uint64_t longest_run(const std::vector<bool>& free_blocks) {
  std::uint64_t longest = 0;
  std::uint64_t length = 0;
  for (const bool free : free_blocks) {
    length = free ? length + 1 : 0;
    longest = std::max(longest, length);
  }
  return longest;
}

// Allocator is deliberately immovable, so the caller constructs it.
void set_free_ranges(disk_space::Allocator& allocator, std::uint64_t blocks,
                     const std::vector<Range>& free_ranges) {
  std::vector<bool> free_blocks(blocks, false);
  for (const auto& [first, end] : free_ranges) {
    std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(first),
              free_blocks.begin() + static_cast<std::ptrdiff_t>(end), true);
  }
  Access::set_l0(allocator, pack_l0(free_blocks));
}

struct Query {
  std::uint64_t needed_blocks;
  std::optional<std::uint64_t> expected;
};

struct BoundaryCase {
  const char* name;
  std::uint64_t blocks;
  std::vector<Range> free_ranges;
  std::vector<Query> queries;
};

void check_boundary_case(const BoundaryCase& test_case) {
  disk_space::Allocator allocator(test_case.blocks * disk_space::block_size_bytes);
  set_free_ranges(allocator, test_case.blocks, test_case.free_ranges);
  for (const auto& query : test_case.queries) {
    const auto actual = Access::find_first_fit(allocator, query.needed_blocks);
    require(actual == query.expected, "need " + std::to_string(query.needed_blocks) +
                                          ": expected " + describe(query.expected) + ", got " +
                                          describe(actual));
  }
}

// Alternating used/free runs. Short runs stress bit handling; long runs make
// whole L1 groups free or unavailable, so all three L1 states appear.
std::vector<bool> random_pattern(std::mt19937_64& rng, std::uint64_t blocks) {
  std::uniform_int_distribution<std::uint64_t> short_run(1, 70);
  std::uniform_int_distribution<std::uint64_t> long_run(1, 1600);
  std::bernoulli_distribution pick_long(0.3);
  std::vector<bool> free_blocks(blocks, false);
  bool free = std::bernoulli_distribution(0.5)(rng);
  std::uint64_t block = 0;
  while (block < blocks) {
    const auto length = pick_long(rng) ? long_run(rng) : short_run(rng);
    const auto end = std::min(block + length, blocks);
    std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(block),
              free_blocks.begin() + static_cast<std::ptrdiff_t>(end), free);
    block = end;
    free = !free;
  }
  return free_blocks;
}

void check_random_patterns() {
  constexpr std::uint64_t seed = 20261104;
  constexpr int pattern_count = 200;
  // Two full L2 regions plus a tail that ends inside an L0 word.
  constexpr std::uint64_t blocks = 2 * blocks_per_l2_region + 700;
  std::mt19937_64 rng(seed);
  for (int pattern = 0; pattern < pattern_count; ++pattern) {
    const auto free_blocks = random_pattern(rng, blocks);
    disk_space::Allocator allocator(blocks * disk_space::block_size_bytes);
    Access::set_l0(allocator, pack_l0(free_blocks));
    const auto expected = oracle(free_blocks);
    const auto longest = longest_run(free_blocks) * disk_space::block_size_bytes;
    require(allocator.largest_free_extent_bytes() == longest,
            "seed " + std::to_string(seed) + " pattern " + std::to_string(pattern) +
                ": largest free extent expected " + std::to_string(longest));
    for (std::uint64_t n = 1; n <= max_request_blocks; ++n) {
      const auto actual = Access::find_first_fit(allocator, n);
      require(actual == expected[n], "seed " + std::to_string(seed) + " pattern " +
                                         std::to_string(pattern) + " need " + std::to_string(n) +
                                         ": expected " + describe(expected[n]) + ", got " +
                                         describe(actual));
    }
  }
}

struct NextFitCase {
  const char* name;
  std::uint64_t blocks;
  std::vector<Range> free_ranges;
  std::uint64_t cursor;
  std::uint64_t needed_blocks;
  std::optional<std::uint64_t> expected;
};

void check_next_fit_cases() {
  constexpr auto region = blocks_per_l2_region;
  const std::vector<NextFitCase> cases{
      {"fit ahead of the cursor wins", 4096, {{10, 20}, {200, 220}}, 100, 10, 200},
      {"nothing ahead: wrap to the lowest fit", 4096, {{10, 20}}, 100, 10, 10},
      {"run straddles cursor, room ahead", 4096, {{90, 110}}, 100, 10, 100},
      // Only 10 blocks lie at/after the cursor; the wrap pass must see past it.
      {"run straddles cursor, too short ahead", 4096, {{90, 110}}, 100, 20, 90},
      // Group 1 is entirely free, but only blocks 700.. are ahead of the cursor.
      {"cursor inside a free group", 4096, {{0, 4096}}, 700, 1024, 700},
      {"ahead too short near the end", 4096, {{0, 4096}}, 3500, 1024, 0},
      {"cursor on the last block", 4096, {{0, 4096}}, 4095, 1, 4095},
      {"cursor on the last block, wrap", 4096, {{0, 4096}}, 4095, 2, 0},
      {"no fit anywhere", 4096, {{0, 5}}, 3, 6, std::nullopt},
      {"ahead crosses into the next L2 region",
       2 * region,
       {{10, 20}, {region - 4, region + 1020}},
       50,
       1024,
       region - 4},
  };
  for (const auto& test_case : cases) {
    disk_space::Allocator allocator(test_case.blocks * disk_space::block_size_bytes);
    set_free_ranges(allocator, test_case.blocks, test_case.free_ranges);
    const auto actual = Access::find_next_fit(allocator, test_case.needed_blocks, test_case.cursor);
    require(actual == test_case.expected, std::string(test_case.name) + ": expected " +
                                              describe(test_case.expected) + ", got " +
                                              describe(actual));
  }
}

void check_random_next_fit() {
  constexpr std::uint64_t seed = 20261107;
  constexpr int pattern_count = 200;
  constexpr int queries_per_pattern = 40;
  constexpr std::uint64_t blocks = 2 * blocks_per_l2_region + 700;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> pick_cursor(0, blocks - 1);
  std::uniform_int_distribution<std::uint64_t> pick_size(1, max_request_blocks);
  for (int pattern = 0; pattern < pattern_count; ++pattern) {
    const auto free_blocks = random_pattern(rng, blocks);
    disk_space::Allocator allocator(blocks * disk_space::block_size_bytes);
    Access::set_l0(allocator, pack_l0(free_blocks));
    for (int query = 0; query < queries_per_pattern; ++query) {
      const auto cursor = pick_cursor(rng);
      const auto n = pick_size(rng);
      const auto expected = model::next_fit(free_blocks, n, cursor);
      const auto actual = Access::find_next_fit(allocator, n, cursor);
      require(actual == expected,
              "seed " + std::to_string(seed) + " pattern " + std::to_string(pattern) + " cursor " +
                  std::to_string(cursor) + " need " + std::to_string(n) + ": expected " +
                  describe(expected) + ", got " + describe(actual));
    }
  }
}

struct LargestCase {
  const char* name;
  std::uint64_t blocks;
  std::vector<Range> free_ranges;
  std::uint64_t expected_blocks;
};

void check_largest_free_extent() {
  constexpr auto region = blocks_per_l2_region;
  const std::vector<LargestCase> cases{
      {"entirely used", 4096, {}, 0},
      {"later run is longer", 4096, {{0, 10}, {100, 300}}, 200},
      {"used L1 group splits runs", 4096, {{0, 512}, {1024, 1536}}, 512},
      {"run crosses L2 region, longer than 4 MiB",
       2 * region,
       {{region - 2000, region + 3000}},
       5000},
      {"run ends at capacity", 4096 + 70, {{4000, 4096 + 70}}, 166},
  };
  for (const auto& test_case : cases) {
    disk_space::Allocator allocator(test_case.blocks * disk_space::block_size_bytes);
    set_free_ranges(allocator, test_case.blocks, test_case.free_ranges);
    const auto actual = allocator.largest_free_extent_bytes();
    const auto expected = test_case.expected_blocks * disk_space::block_size_bytes;
    require(actual == expected, std::string(test_case.name) + ": expected " +
                                    std::to_string(expected) + ", got " + std::to_string(actual));
  }

  // Public path only: a fresh 1 TiB allocator reports all of it, not a 4 MiB cap.
  disk_space::Allocator full_size;
  require(full_size.largest_free_extent_bytes() == disk_space::default_capacity_bytes,
          "fresh 1 TiB allocator: largest free extent is not 1 TiB");
  // After one allocation at block 0, the rest is still one run.
  disk_space::Allocator small(16 * 1024 * 1024);
  require(small.allocate(disk_space::block_size_bytes).has_value(), "allocation failed");
  require(small.largest_free_extent_bytes() == 16 * 1024 * 1024 - disk_space::block_size_bytes,
          "largest free extent after one allocation is wrong");
}

}  // namespace

int main() {
  constexpr auto region = blocks_per_l2_region;
  const std::vector<BoundaryCase> cases{
      {"request longer than capacity", 70, {{0, 70}}, {{70, 0}, {71, std::nullopt}}},
      {"entirely used", 4096, {}, {{1, std::nullopt}}},
      {"run crosses L0 word", 4096, {{60, 68}}, {{8, 60}, {9, std::nullopt}}},
      {"run crosses L1 group", 4096, {{500, 530}}, {{30, 500}, {31, std::nullopt}}},
      // Group 1 (blocks 512..1023) is entirely used; both neighbors touch its edges.
      {"used L1 group breaks a run",
       4096,
       {{502, 512}, {1024, 1034}},
       {{10, 502}, {11, std::nullopt}}},
      {"run spans a free L1 group", 4096, {{100, 1124}}, {{1024, 100}, {1025, std::nullopt}}},
      {"run crosses L2 region",
       region + 4096,
       {{region - 1000, region + 24}},
       {{1024, region - 1000}, {1025, std::nullopt}}},
      {"skips a fully used L2 region", region + 4096, {{region, region + 1}}, {{1, region}}},
      {"used L2 region breaks a run",
       2 * region + 4096,
       {{region - 10, region}, {2 * region, 2 * region + 10}},
       {{10, region - 10}, {11, std::nullopt}}},
      {"lowest address wins", 4096, {{0, 5}, {1000, 2000}}, {{5, 0}, {6, 1000}, {1000, 1000}}},
      {"run ends at capacity",
       4096 + 70,
       {{4096 + 60, 4096 + 70}},
       {{10, 4096 + 60}, {11, std::nullopt}}},
      {"used block splits a run",
       4096,
       {{0, 63}, {64, 128}},
       {{63, 0}, {64, 64}, {65, std::nullopt}}},
  };

  for (const auto& test_case : cases) {
    try {
      check_boundary_case(test_case);
      std::cout << "PASS: " << test_case.name << '\n';
    } catch (const std::exception& error) {
      std::cerr << "FAIL: " << test_case.name << ": " << error.what() << '\n';
      return 1;
    }
  }

  try {
    const disk_space::Allocator full_size;  // fresh 1 TiB: no repacking needed
    require(Access::find_first_fit(full_size, 1024) == 0, "fresh 1 TiB allocator has no fit at 0");
    std::cout << "PASS: entirely free 1 TiB\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: entirely free 1 TiB: " << error.what() << '\n';
    return 1;
  }

  try {
    check_next_fit_cases();
    std::cout << "PASS: next fit cases\n";
    check_random_next_fit();
    std::cout << "PASS: random next fit matches model\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: next fit: " << error.what() << '\n';
    return 1;
  }

  try {
    check_largest_free_extent();
    std::cout << "PASS: largest free extent\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: largest free extent: " << error.what() << '\n';
    return 1;
  }

  try {
    check_random_patterns();
    std::cout << "PASS: random patterns match brute force\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: random patterns: " << error.what() << '\n';
    return 1;
  }
}
