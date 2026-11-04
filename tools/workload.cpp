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

}  // namespace

// Boundary check: after this, the loop trusts the scenario.
void validate_scenario(const Scenario& scenario) {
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
}

namespace detail {

SizeSampler::SizeSampler(const std::vector<SizeBand>& bands) : bands_(bands) {
  std::vector<double> weights;
  for (const auto& band : bands) {
    weights.push_back(band.weight);
  }
  pick_band_ = std::discrete_distribution<std::size_t>(weights.begin(), weights.end());
}

std::uint64_t SizeSampler::operator()(std::mt19937_64& rng) {
  const auto& band = bands_[pick_band_(rng)];
  return std::uniform_int_distribution<std::uint64_t>(band.min_blocks, band.max_blocks)(rng);
}

Record to_record(Extent extent) {
  return {static_cast<std::uint32_t>(extent.offset_bytes / block_size_bytes),
          static_cast<std::uint16_t>(extent.size_bytes / block_size_bytes)};
}

Extent to_extent(Record record) {
  return {record.first_block * block_size_bytes, record.block_count * block_size_bytes};
}

}  // namespace detail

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

}  // namespace disk_space::workload
