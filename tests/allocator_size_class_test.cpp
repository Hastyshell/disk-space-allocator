#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

using Access = disk_space::AllocatorTestAccess;
using Classes = std::bitset<112>;
using Range = std::pair<std::uint64_t, std::uint64_t>;  // [first, end) in blocks

constexpr std::uint64_t blocks_per_group = 512;
constexpr std::uint64_t cap_blocks = 1024;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Independent statement of the class rule: keep the top 5 bits of the length,
// capped at 1024 blocks.
std::uint64_t top_five_bits(std::uint64_t length) {
  length = std::min(length, cap_blocks);
  int width = 0;
  while ((length >> width) != 0) {
    ++width;
  }
  const int dropped = std::max(0, width - 5);
  return (length >> dropped) << dropped;
}

void size_classes_follow_the_rule() {
  std::set<std::size_t> seen;
  std::size_t previous = 0;
  for (std::uint64_t length = 1; length <= 3000; ++length) {
    const auto c = Access::size_class(length);
    require(c < 112, "class out of range for length " + std::to_string(length));
    require(c >= previous, "classes not ordered by length at " + std::to_string(length));
    require(Access::class_min(c) == top_five_bits(length),
            "class_min(size_class(" + std::to_string(length) + ")) is not its top 5 bits");
    previous = c;
    seen.insert(c);
  }
  require(seen.size() == 112, "expected all 112 classes to be used");
  require(Access::size_class(31) == 30 && Access::size_class(32) == 31, "exact range ends at 31");
  require(Access::size_class(1024) == 111 && Access::size_class(1023) == 110, "top classes");
}

// Brute force: classes of the free runs that start inside each group.
std::vector<Classes> expected_group_classes(const std::vector<bool>& free_blocks) {
  const std::uint64_t blocks = free_blocks.size();
  std::vector<Classes> result((blocks + blocks_per_group - 1) / blocks_per_group);
  for (std::uint64_t block = 0; block < blocks; ++block) {
    const bool starts_run = free_blocks[block] && (block == 0 || !free_blocks[block - 1]);
    if (!starts_run) {
      continue;
    }
    std::uint64_t length = 0;
    while (block + length < blocks && free_blocks[block + length] && length < cap_blocks) {
      ++length;
    }
    // The class index is the rank of the class_min among all distinct class_mins.
    std::set<std::uint64_t> mins;
    for (std::uint64_t l = 1; l <= length; ++l) {
      mins.insert(top_five_bits(l));
    }
    result[block / blocks_per_group].set(mins.size() - 1);
  }
  return result;
}

std::vector<std::uint64_t> pack_l0(const std::vector<bool>& free_blocks) {
  std::vector<std::uint64_t> words((free_blocks.size() + 63) / 64, 0);
  for (std::size_t block = 0; block < free_blocks.size(); ++block) {
    if (free_blocks[block]) {
      words[block / 64] |= std::uint64_t{1} << (block % 64);
    }
  }
  return words;
}

void check_layout(const std::vector<bool>& free_blocks, const std::string& what) {
  disk_space::Allocator allocator(free_blocks.size() * disk_space::block_size_bytes);
  Access::set_l0(allocator, pack_l0(free_blocks));
  const auto expected = expected_group_classes(free_blocks);
  for (std::size_t group = 0; group < expected.size(); ++group) {
    require(Access::group_classes(allocator, group) == expected[group],
            what + ": group " + std::to_string(group) + " classes differ");
  }
}

std::vector<bool> layout(std::uint64_t blocks, const std::vector<Range>& free_ranges) {
  std::vector<bool> free_blocks(blocks, false);
  for (const auto& [first, end] : free_ranges) {
    std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(first),
              free_blocks.begin() + static_cast<std::ptrdiff_t>(end), true);
  }
  return free_blocks;
}

void group_classes_boundary_cases() {
  // A run from the end of group 0 into group 1 belongs to group 0 only.
  check_layout(layout(2048, {{500, 530}}), "run crosses a group boundary");
  // Block 512 is free but so is 511: group 1 has no run start.
  check_layout(layout(2048, {{511, 1300}}), "run continues into the next group");
  // Longer than 1024: capped into the top class.
  check_layout(layout(4096, {{3, 3000}}), "run longer than 1024 blocks");
  check_layout(layout(4096, {{0, 4096}}), "everything free");
  check_layout(layout(4096, {}), "everything used");
  // Ends at a capacity inside a word: padding bits must not extend the run.
  check_layout(layout(4096 + 70, {{4096 + 10, 4096 + 70}}), "run ends at capacity");
  // Starts on block 0 and on every word boundary.
  check_layout(layout(1024, {{0, 1}, {64, 66}, {128, 131}, {192, 256}}), "starts on word edges");
}

void group_classes_match_brute_force() {
  constexpr std::uint64_t seed = 20261108;
  constexpr std::uint64_t blocks = 2 * 131072 + 700;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> short_run(1, 70);
  std::uniform_int_distribution<std::uint64_t> long_run(1, 2500);
  std::bernoulli_distribution pick_long(0.3);
  for (int pattern = 0; pattern < 30; ++pattern) {
    std::vector<bool> free_blocks(blocks, false);
    bool free = pattern % 2 == 0;
    for (std::uint64_t block = 0; block < blocks;) {
      const auto end = std::min(block + (pick_long(rng) ? long_run(rng) : short_run(rng)), blocks);
      std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(block),
                free_blocks.begin() + static_cast<std::ptrdiff_t>(end), free);
      block = end;
      free = !free;
    }
    check_layout(free_blocks,
                 "seed " + std::to_string(seed) + " pattern " + std::to_string(pattern));
  }
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"size classes follow the rule", size_classes_follow_the_rule},
      {"group classes boundary cases", group_classes_boundary_cases},
      {"group classes match brute force", group_classes_match_brute_force},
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
