#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

constexpr auto all_free = std::numeric_limits<std::uint64_t>::max();

void require(bool condition, std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

void check_words(const std::vector<std::uint64_t>& words, std::size_t expected_size,
                 std::uint64_t expected_last, std::string_view label) {
  require(words.size() == expected_size, std::string(label) + ": wrong word count");
  require(words.back() == expected_last, std::string(label) + ": wrong final word");
  require(std::all_of(words.begin(), words.end() - 1,
                      [](std::uint64_t word) { return word == all_free; }),
          std::string(label) + ": expected preceding words to be entirely free");
}

struct InitialStateCase {
  const char* name;
  std::uint64_t blocks;
  std::size_t l0_words;
  std::uint64_t l0_last;
  std::size_t l1_words;
  std::uint64_t l1_last;
  std::size_t l2_words;
  std::uint64_t l2_last;
};

void check_initial_state(const InitialStateCase& test_case) {
  const auto capacity = test_case.blocks * disk_space::block_size_bytes;
  disk_space::Allocator allocator(capacity);

  check_words(disk_space::AllocatorTestAccess::l0(allocator), test_case.l0_words, test_case.l0_last,
              "L0");
  check_words(disk_space::AllocatorTestAccess::l1(allocator), test_case.l1_words, test_case.l1_last,
              "L1");
  check_words(disk_space::AllocatorTestAccess::l2(allocator), test_case.l2_words, test_case.l2_last,
              "L2");

  const auto state = allocator.snapshot();
  require(state.capacity_bytes == capacity, "wrong capacity");
  require(state.used_bytes == 0 && state.live_allocations == 0, "allocator did not start empty");
  require(state.successful_allocations == 0 && state.successful_releases == 0,
          "operation counts did not start at zero");
  require(state.total_allocated_bytes == 0 && state.total_released_bytes == 0,
          "lifetime byte totals did not start at zero");
  const auto bitmap_bytes =
      (test_case.l0_words + test_case.l1_words + test_case.l2_words) * sizeof(std::uint64_t);
  require(state.metadata_bytes >= bitmap_bytes + sizeof(disk_space::Allocator),
          "metadata accounting omits reserved storage");
  require(state.peak_metadata_bytes == state.metadata_bytes, "unexpected metadata peak");
}

void check_invalid_capacities() {
  const std::array capacities{
      std::uint64_t{0},
      std::uint64_t{1},
      disk_space::block_size_bytes - 1,
      disk_space::block_size_bytes + 1,
      disk_space::default_capacity_bytes + disk_space::block_size_bytes,
      std::numeric_limits<std::uint64_t>::max(),
  };
  for (const auto capacity : capacities) {
    bool rejected = false;
    try {
      disk_space::Allocator allocator(capacity);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "invalid capacity was not rejected with std::invalid_argument");
  }
}

}  // namespace

int main() {
  const std::array cases{
      InitialStateCase{"one block", 1, 1, 1, 1, 1, 1, 1},
      InitialStateCase{"before L0 word boundary", 63, 1, all_free >> 1, 1, 1, 1, 1},
      InitialStateCase{"L0 word boundary", 64, 1, all_free, 1, 1, 1, 1},
      InitialStateCase{"after L0 word boundary", 65, 2, 1, 1, 1, 1, 1},
      InitialStateCase{"70-block example", 70, 2, 0x3f, 1, 1, 1, 1},
      InitialStateCase{"before L1 group boundary", 511, 8, all_free >> 1, 1, 1, 1, 1},
      InitialStateCase{"L1 group boundary", 512, 8, all_free, 1, 3, 1, 1},
      InitialStateCase{"after L1 group boundary", 513, 9, 1, 1, 7, 1, 1},
      InitialStateCase{"before L1 word boundary", 16383, 256, all_free >> 1, 1, all_free >> 1, 1,
                       1},
      InitialStateCase{"L1 word boundary", 16384, 256, all_free, 1, all_free, 1, 1},
      InitialStateCase{"after L1 word boundary", 16385, 257, 1, 2, 1, 1, 1},
      InitialStateCase{"before L2 region boundary", 131071, 2048, all_free >> 1, 8, all_free >> 1,
                       1, 1},
      InitialStateCase{"L2 region boundary", 131072, 2048, all_free, 8, all_free, 1, 1},
      InitialStateCase{"after L2 region boundary", 131073, 2049, 1, 9, 1, 1, 3},
      InitialStateCase{"L2 word boundary", 8388608, 131072, all_free, 512, all_free, 1, all_free},
      InitialStateCase{"after L2 word boundary", 8388609, 131073, 1, 513, 1, 2, 1},
      InitialStateCase{"1 TiB", 268435456, 4194304, all_free, 16384, all_free, 32, all_free},
  };

  for (const auto& test_case : cases) {
    try {
      check_initial_state(test_case);
      std::cout << "PASS: " << test_case.name << '\n';
    } catch (const std::exception& error) {
      std::cerr << "FAIL: " << test_case.name << ": " << error.what() << '\n';
      return 1;
    }
  }

  try {
    check_invalid_capacities();
    std::cout << "PASS: invalid capacities\n";
  } catch (const std::exception& error) {
    std::cerr << "FAIL: invalid capacities: " << error.what() << '\n';
    return 1;
  }
}
