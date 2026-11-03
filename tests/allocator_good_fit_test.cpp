#include <algorithm>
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
#include "extent_sim.hpp"

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::experiments::ExtentSim;
using disk_space::experiments::Policy;
using Access = disk_space::AllocatorTestAccess;
using Range = std::pair<std::uint64_t, std::uint64_t>;  // [first, end) in blocks

constexpr unsigned class_sub_bits = 4;  // 112 classes, as in the allocator

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string describe(std::optional<std::uint64_t> value) {
  return value ? std::to_string(*value) : "none";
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

std::vector<bool> layout(std::uint64_t blocks, const std::vector<Range>& free_ranges) {
  std::vector<bool> free_blocks(blocks, false);
  for (const auto& [first, end] : free_ranges) {
    std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(first),
              free_blocks.begin() + static_cast<std::ptrdiff_t>(end), true);
  }
  return free_blocks;
}

// The allocator's search must pick exactly what the simulator's good fit picks.
void require_same_choice(const std::vector<bool>& free_blocks,
                         const std::vector<std::uint64_t>& sizes, const std::string& what) {
  Allocator allocator(free_blocks.size() * block_size_bytes);
  Access::set_l0(allocator, pack_l0(free_blocks));
  const ExtentSim sim(free_blocks, Policy::good_fit_own_class, class_sub_bits);
  for (const auto n : sizes) {
    const auto expected = sim.choose(n);
    const auto actual = Access::find_good_fit(allocator, n);
    require(actual == expected, what + ": need " + std::to_string(n) + ": expected " +
                                    describe(expected) + ", got " + describe(actual));
  }
}

void hand_built_cases() {
  // Own class first: 5 is exact, so the 5-block hole wins over the earlier 8.
  require_same_choice(layout(4096, {{0, 8}, {100, 105}}), {5}, "exact own class");
  require(Access::size_class(1000) == Access::size_class(995), "setup: 995 and 1000 share a class");
  // Own class holds a too-short run first (995 at block 0), then one that fits.
  require_same_choice(layout(8192, {{0, 995}, {2000, 3000}, {4000, 6000}}), {1000, 995, 996},
                      "own class with a short member");
  // No own-class member: smallest larger class, its lowest address.
  require_same_choice(layout(8192, {{0, 3000}, {4000, 4040}, {5000, 5050}}), {33, 41, 2},
                      "smallest larger class");
  // Runs of 1024+ blocks share the top class; lowest address wins.
  require_same_choice(layout(8192, {{100, 2000}, {3000, 8192}}), {1024, 512, 1}, "top class");
  require_same_choice(layout(4096, {{0, 10}}), {11, 1024}, "nothing fits");
  require_same_choice(layout(4096, {}), {1}, "everything used");
  // A run that starts in one group and ends in the next is found from its start.
  require_same_choice(layout(4096, {{500, 530}}), {30, 31}, "run crosses a group");
}

void random_layouts_match_simulator() {
  constexpr std::uint64_t seed = 20261110;
  constexpr std::uint64_t blocks = 2 * 131072 + 700;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> short_run(1, 70);
  std::uniform_int_distribution<std::uint64_t> long_run(1, 2500);
  std::bernoulli_distribution pick_long(0.3);
  std::uniform_int_distribution<std::uint64_t> any_size(1, 1024);
  for (int pattern = 0; pattern < 40; ++pattern) {
    std::vector<bool> free_blocks(blocks, false);
    bool free = pattern % 2 == 0;
    for (std::uint64_t block = 0; block < blocks;) {
      const auto end = std::min(block + (pick_long(rng) ? long_run(rng) : short_run(rng)), blocks);
      std::fill(free_blocks.begin() + static_cast<std::ptrdiff_t>(block),
                free_blocks.begin() + static_cast<std::ptrdiff_t>(end), free);
      block = end;
      free = !free;
    }
    std::vector<std::uint64_t> sizes{1, 2, 31, 32, 33, 63, 64, 65, 511, 512, 513, 1023, 1024};
    for (int i = 0; i < 60; ++i) {
      sizes.push_back(any_size(rng));
    }
    require_same_choice(free_blocks, sizes,
                        "seed " + std::to_string(seed) + " pattern " + std::to_string(pattern));
  }
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"hand-built cases", hand_built_cases},
      {"random layouts match simulator", random_layouts_match_simulator},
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
