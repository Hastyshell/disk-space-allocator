#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

// Independent brute-force model of the allocation policy, over one bool per
// block (true = free). Shared by tests; deliberately unrelated to the bitmap code.
namespace model {

// Next fit: the lowest start s >= cursor with blocks [s, s + n) free; if there
// is none, the lowest such s < cursor (the search wraps around once).
// cursor = 0 is plain first fit.
inline std::optional<std::uint64_t> next_fit(const std::vector<bool>& free_blocks, std::uint64_t n,
                                             std::uint64_t cursor) {
  std::optional<std::uint64_t> wrapped;
  const std::uint64_t size = free_blocks.size();
  std::uint64_t block = 0;
  while (block < size) {
    if (!free_blocks[block]) {
      ++block;
      continue;
    }
    const auto run_start = block;
    while (block < size && free_blocks[block]) {
      ++block;
    }
    const auto run_end = block;
    // Runs arrive in address order, so the first one with room at/after the cursor wins.
    const auto ahead = std::max(run_start, cursor);
    if (ahead + n <= run_end) {
      return ahead;
    }
    if (!wrapped && run_start < cursor && run_start + n <= run_end) {
      wrapped = run_start;
    }
  }
  return wrapped;
}

// Where the cursor goes after allocating n blocks at start: just past them,
// wrapping to 0 at the end of the address range.
inline std::uint64_t advance(std::uint64_t start, std::uint64_t n, std::uint64_t blocks) {
  return start + n == blocks ? 0 : start + n;
}

}  // namespace model
