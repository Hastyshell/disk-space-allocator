#pragma once

#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <random>
#include <stdexcept>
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

// Throws std::invalid_argument unless 0 <= p < 0.5 and every band satisfies
// 1 <= min <= max <= 1024 blocks with positive weight.
void validate_scenario(const Scenario& scenario);

namespace detail {

// Draws request sizes, in blocks: first a band by weight, then uniformly within it.
class SizeSampler {
 public:
  explicit SizeSampler(const std::vector<SizeBand>& bands);
  std::uint64_t operator()(std::mt19937_64& rng);

 private:
  const std::vector<SizeBand>& bands_;
  std::discrete_distribution<std::size_t> pick_band_;
};

Record to_record(Extent extent);
Extent to_extent(Record record);

}  // namespace detail

// Runs random writes and deletes against an empty allocator until the first
// allocation fails with no_contiguous_space. Each step deletes a uniformly chosen
// live record with probability release_probability (or writes, if none is live).
// On return, `live` holds the records still allocated at full.
//
// Target is disk_space::Allocator or any type with the same allocate, release,
// snapshot, and largest_free_extent_bytes members (e.g. a policy simulator).
// For one seed and scenario, every target sees the same sequence of request sizes
// and delete picks until its first failure, so policies compare pairwise.
//
// Throws std::invalid_argument for a malformed scenario or a non-empty allocator,
// std::logic_error if the allocator breaks its contract.
template <typename Target>
Result run_until_full(Target& allocator, const Scenario& scenario, std::uint64_t seed,
                      std::vector<Record>& live) {
  validate_scenario(scenario);
  if (allocator.snapshot().used_bytes != 0) {
    throw std::invalid_argument(scenario.name + ": allocator must start empty");
  }
  live.clear();
  std::mt19937_64 rng(seed);
  detail::SizeSampler next_size(scenario.sizes);
  std::bernoulli_distribution delete_next(scenario.release_probability);

  for (;;) {
    if (!live.empty() && delete_next(rng)) {
      // Delete one uniformly chosen live record. Swap-remove: O(1); order is
      // irrelevant because picks are uniform.
      const auto index = std::uniform_int_distribution<std::size_t>(0, live.size() - 1)(rng);
      const auto record = live[index];
      live[index] = live.back();
      live.pop_back();
      if (!allocator.release(detail::to_extent(record))) {
        throw std::logic_error("allocator rejected the release of a live record");
      }
      continue;
    }
    const auto size_bytes = next_size(rng) * block_size_bytes;
    const auto extent = allocator.allocate(size_bytes);
    if (extent) {
      live.push_back(detail::to_record(*extent));
      continue;
    }
    // The size came from a validated band, so only "full" is a legitimate failure.
    if (extent.error() != AllocationError::no_contiguous_space) {
      throw std::logic_error("allocator rejected a valid request size");
    }
    // Single-threaded: nothing changes between the failure and these observations.
    return Result{
        .at_full = allocator.snapshot(),
        .failed_request_bytes = size_bytes,
        .largest_free_extent_bytes = allocator.largest_free_extent_bytes(),
        .record_bytes = live.capacity() * sizeof(Record),
    };
  }
}

}  // namespace disk_space::workload
