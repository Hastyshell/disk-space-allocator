#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using Access = disk_space::AllocatorTestAccess;

constexpr std::size_t classes = 112;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// The incrementally maintained index must equal a from-scratch computation:
// each group's bits match group_classes(), counts match, the summary mirrors
// nonzero words, and next_group_with_class agrees with a linear scan.
void require_index_consistent(const Allocator& allocator, const std::string& what) {
  const auto groups = Access::group_count(allocator);
  std::vector<std::uint64_t> counts(classes, 0);
  for (std::size_t group = 0; group < groups; ++group) {
    const auto expected = Access::group_classes(allocator, group);
    for (std::size_t c = 0; c < classes; ++c) {
      require(
          Access::group_has_class(allocator, c, group) == expected.test(c),
          what + ": class " + std::to_string(c) + " bit wrong for group " + std::to_string(group));
      counts[c] += expected.test(c) ? 1 : 0;
    }
  }
  for (std::size_t c = 0; c < classes; ++c) {
    require(Access::class_group_count(allocator, c) == counts[c],
            what + ": class " + std::to_string(c) + " count wrong");
    for (std::size_t w = 0; w < Access::class_words(allocator); ++w) {
      require(Access::summary_bit(allocator, c, w) == (Access::class_word(allocator, c, w) != 0),
              what + ": summary bit wrong for class " + std::to_string(c));
    }
  }
}

void require_next_matches_scan(const Allocator& allocator, std::size_t c, std::size_t from,
                               const std::string& what) {
  std::optional<std::size_t> expected;
  for (auto g = from; g < Access::group_count(allocator); ++g) {
    if (Access::group_has_class(allocator, c, g)) {
      expected = g;
      break;
    }
  }
  require(Access::next_group_with_class(allocator, c, from) == expected,
          what + ": next_group_with_class(" + std::to_string(c) + ", " + std::to_string(from) +
              ") wrong");
}

void fresh_allocators_are_indexed() {
  for (const std::uint64_t blocks : {1ULL, 70ULL, 512ULL, 513ULL, 4096ULL + 70, 70000ULL}) {
    Allocator allocator(blocks * block_size_bytes);
    require_index_consistent(allocator, std::to_string(blocks) + " blocks");
    // One free run from block 0: its class is in group 0 only.
    const auto c = Access::size_class(blocks);
    require(Access::next_group_with_class(allocator, c, 0) == std::optional<std::size_t>(0),
            "fresh allocator's run not found in group 0");
  }
}

// 2^21 + 70 blocks: 4097 groups, so class bitmaps span 65 words and the summary
// spans 2 words. Runs placed around the summary-word boundary (group 4096).
void summary_crosses_words() {
  constexpr std::uint64_t blocks = (std::uint64_t{1} << 21) + 70;
  Allocator allocator(blocks * block_size_bytes);
  std::vector<std::uint64_t> l0((blocks + 63) / 64, 0);
  const auto free_range = [&](std::uint64_t first, std::uint64_t end) {
    for (auto b = first; b < end; ++b) {
      l0[b / 64] |= std::uint64_t{1} << (b % 64);
    }
  };
  free_range(10, 15);                              // group 0, class of 5
  free_range(4095 * 512 + 100, 4095 * 512 + 105);  // group 4095, class of 5
  free_range(4096 * 512 + 3, 4096 * 512 + 8);      // group 4096 (summary word 1), class of 5
  Access::set_l0(allocator, std::move(l0));
  require_index_consistent(allocator, "summary across words");
  const auto c = Access::size_class(5);
  for (const std::size_t from : {0UL, 1UL, 63UL, 64UL, 4095UL, 4096UL, 4097UL}) {
    require_next_matches_scan(allocator, c, from, "summary across words");
  }
}

// Edge of the refresh window: a run of exactly 1023 blocks starting on group 0's
// last block (511) ends just before block b = 1534. Releasing b merges it into a
// run of 1024+ blocks, changing group 0's class 110 -> 111 although group 0 is
// 1023 blocks left of b.
void merge_reaches_back_1023_blocks() {
  constexpr std::uint64_t blocks = 4096;
  Allocator allocator(blocks * block_size_bytes);
  std::vector<std::uint64_t> l0(blocks / 64, 0);
  for (std::uint64_t b = 511; b < 2048; ++b) {
    if (b != 1534) {
      l0[b / 64] |= std::uint64_t{1} << (b % 64);
    }
  }
  Access::set_l0(allocator, std::move(l0));
  require(Access::group_has_class(allocator, Access::size_class(1023), 0), "setup: class 110");
  require(allocator.release({1534 * block_size_bytes, block_size_bytes}).has_value(), "release");
  require_index_consistent(allocator, "merge 1023 + 1");
  require(Access::group_has_class(allocator, Access::size_class(1024), 0), "group 0 not 111");
}

void random_operations_keep_index_consistent() {
  constexpr std::uint64_t seed = 20261109;
  // 70 groups (bitmaps span 2 words) and a tail that ends inside a word.
  constexpr std::uint64_t blocks = 70 * 512 + 37;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> size(1, 1024);
  std::bernoulli_distribution release(0.45);
  std::uniform_int_distribution<std::size_t> any_class(0, classes - 1);
  Allocator allocator(blocks * block_size_bytes);
  std::vector<Extent> live;
  for (int step = 0; step < 1500; ++step) {
    const auto at = "seed " + std::to_string(seed) + " step " + std::to_string(step);
    if (!live.empty() && release(rng)) {
      const auto index = std::uniform_int_distribution<std::size_t>(0, live.size() - 1)(rng);
      require(allocator.release(live[index]).has_value(), at + ": release failed");
      live[index] = live.back();
      live.pop_back();
    } else if (const auto extent = allocator.allocate(size(rng) * block_size_bytes)) {
      live.push_back(*extent);
    }
    require_index_consistent(allocator, at);
    require_next_matches_scan(allocator, any_class(rng),
                              std::uniform_int_distribution<std::size_t>(0, 70)(rng), at);
  }
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"fresh allocators are indexed", fresh_allocators_are_indexed},
      {"summary crosses words", summary_crosses_words},
      {"merge reaches back 1023 blocks", merge_reaches_back_1023_blocks},
      {"random operations keep index consistent", random_operations_keep_index_consistent},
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
