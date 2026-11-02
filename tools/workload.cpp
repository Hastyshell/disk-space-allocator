#include "workload.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <vector>

namespace disk_space::workload {
namespace {

constexpr std::uint64_t max_request_blocks = max_request_bytes / block_size_bytes;

// Narrowing into Record is safe because of these allocator limits.
static_assert(sizeof(Record) == 8);
static_assert(default_capacity_bytes / block_size_bytes <=
              std::numeric_limits<std::uint32_t>::max());
static_assert(max_request_blocks <= std::numeric_limits<std::uint16_t>::max());

// Boundary check: after this, the loop trusts the scenario.
void validate(const Allocator& allocator, const Scenario& scenario) {
  const auto p = scenario.release_probability;
  if (!(p >= 0.0 && p < 0.5)) {  // written this way so NaN is rejected too
    throw std::invalid_argument(scenario.name + ": release probability must be in [0, 0.5)");
  }
  if (scenario.sizes.empty()) {
    throw std::invalid_argument(scenario.name + ": no request sizes");
  }
  for (const auto& band : scenario.sizes) {
    if (band.min_blocks < 1 || band.min_blocks > band.max_blocks ||
        band.max_blocks > max_request_blocks || !(band.weight > 0.0)) {
      throw std::invalid_argument(scenario.name + ": size band must satisfy 1 <= min <= max <= " +
                                  std::to_string(max_request_blocks) + " with positive weight");
    }
  }
  if (allocator.snapshot().used_bytes != 0) {
    throw std::invalid_argument(scenario.name + ": allocator must start empty");
  }
}

// Draws request sizes, in blocks: first a band by weight, then uniformly within it.
class SizeSampler {
 public:
  explicit SizeSampler(const std::vector<SizeBand>& bands) : bands_(bands) {
    std::vector<double> weights;
    for (const auto& band : bands) {
      weights.push_back(band.weight);
    }
    pick_band_ = std::discrete_distribution<std::size_t>(weights.begin(), weights.end());
  }

  std::uint64_t operator()(std::mt19937_64& rng) {
    const auto& band = bands_[pick_band_(rng)];
    return std::uniform_int_distribution<std::uint64_t>(band.min_blocks, band.max_blocks)(rng);
  }

 private:
  const std::vector<SizeBand>& bands_;
  std::discrete_distribution<std::size_t> pick_band_;
};

Record to_record(Extent extent) {
  return {static_cast<std::uint32_t>(extent.offset_bytes / block_size_bytes),
          static_cast<std::uint16_t>(extent.size_bytes / block_size_bytes)};
}

Extent to_extent(Record record) {
  return {record.first_block * block_size_bytes, record.block_count * block_size_bytes};
}

// Deletes one uniformly chosen live record.
void release_random(Allocator& allocator, std::vector<Record>& live, std::mt19937_64& rng) {
  const auto index = std::uniform_int_distribution<std::size_t>(0, live.size() - 1)(rng);
  const auto record = live[index];
  // Swap-remove: O(1); order is irrelevant because picks are uniform.
  live[index] = live.back();
  live.pop_back();
  if (!allocator.release(to_extent(record))) {
    throw std::logic_error("allocator rejected the release of a live record");
  }
}

}  // namespace

double churn_factor(double release_probability) {
  return (1.0 - release_probability) / (1.0 - 2.0 * release_probability);
}

const std::vector<Scenario>& standard_scenarios() {
  // Sizes in 4 KiB blocks. Weighted bands express mixes, e.g. bimodal.
  static const std::vector<Scenario> scenarios{
      {"fixed-1m", {{256, 256, 1.0}}, 0.49},                // fixed-size chunk store
      {"small", {{1, 16, 1.0}}, 0.45},                      // small files, metadata
      {"large", {{256, 1024, 1.0}}, 0.49},                  // video, backup chunks
      {"uniform", {{1, 1024, 1.0}}, 0.49},                  // no particular pattern
      {"bimodal", {{1, 4, 0.9}, {1024, 1024, 0.1}}, 0.49},  // mostly tiny, some 4 MiB
  };
  return scenarios;
}

double Result::utilization() const {
  return static_cast<double>(at_full.used_bytes) / static_cast<double>(at_full.capacity_bytes);
}

Result run_until_full(Allocator& allocator, const Scenario& scenario, std::uint64_t seed,
                      std::vector<Record>& live) {
  validate(allocator, scenario);
  live.clear();
  std::mt19937_64 rng(seed);
  SizeSampler next_size(scenario.sizes);
  std::bernoulli_distribution delete_next(scenario.release_probability);

  for (;;) {
    if (!live.empty() && delete_next(rng)) {
      release_random(allocator, live, rng);
      continue;
    }
    const auto size_bytes = next_size(rng) * block_size_bytes;
    const auto extent = allocator.allocate(size_bytes);
    if (extent) {
      live.push_back(to_record(*extent));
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
