#pragma once

#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <string>
#include <vector>

namespace disk_space::workload {

// Requests in this band are uniformly sized in [min_blocks, max_blocks];
// a request picks a band with probability proportional to its weight.
struct SizeBand {
  std::uint32_t min_blocks;
  std::uint32_t max_blocks;
  double weight;
};

// One business pattern: a size mix and the chance that a step deletes
// instead of writes. Example: bimodal = {{1, 4, 0.9}, {1024, 1024, 0.1}}.
struct Scenario {
  std::string name;
  std::vector<SizeBand> sizes;
  // In [0, 0.5). At 0.5 or above, usage stops growing and the run never fills.
  double release_probability;
};

// One live allocation as the runner remembers it: 8 bytes instead of Extent's 16.
// Block indices fit in 32 bits (at most 2^28 blocks); lengths fit in 16 (<= 1024).
struct Record {
  std::uint32_t first_block;
  std::uint16_t block_count;
};

// State observed at the first failed allocation ("full").
struct Result {
  Snapshot at_full;
  std::uint64_t failed_request_bytes;
  std::uint64_t largest_free_extent_bytes;
  std::size_t record_bytes;  // reserved capacity of the live-record list

  // Used bytes divided by capacity at full.
  [[nodiscard]] double utilization() const;
};

// Each step grows usage by (1 - 2p) mean requests and allocates (1 - p) of one,
// so at full: total_allocated_bytes ~= churn_factor(p) * used_bytes.
// Example: p = 0.49 gives 25.5; p = 0.45 gives 5.5.
[[nodiscard]] double churn_factor(double release_probability);

// The five scenarios from the design, in report order:
// fixed-1m, small (p = 0.45, to bound its step count), large, uniform, bimodal.
[[nodiscard]] const std::vector<Scenario>& standard_scenarios();

// Runs random writes and deletes against an empty allocator until the first
// allocation fails with no_contiguous_space. Each step deletes a uniformly chosen
// live record with probability release_probability (or writes, if none is live).
// On return, `live` holds the records still allocated at full.
// Throws std::invalid_argument for a malformed scenario or a non-empty allocator,
// std::logic_error if the allocator breaks its contract.
Result run_until_full(Allocator& allocator, const Scenario& scenario, std::uint64_t seed,
                      std::vector<Record>& live);

}  // namespace disk_space::workload
