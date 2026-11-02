#include "workload.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::workload::churn_factor;
using disk_space::workload::Record;
using disk_space::workload::run_until_full;
using disk_space::workload::Scenario;

constexpr std::uint64_t mib = 1024 * 1024;
constexpr std::uint64_t capacity = 64 * mib;  // 16384 blocks: fills in milliseconds

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

const Scenario uniform{"uniform", {{1, 1024, 1.0}}, 0.3};
const Scenario bimodal{"bimodal", {{1, 4, 0.9}, {1024, 1024, 0.1}}, 0.3};
const Scenario fixed{"fixed 1 MiB", {{256, 256, 1.0}}, 0.3};

bool in_some_band(const Scenario& scenario, std::uint64_t blocks) {
  for (const auto& band : scenario.sizes) {
    if (blocks >= band.min_blocks && blocks <= band.max_blocks) {
      return true;
    }
  }
  return false;
}

bool same_snapshot(const disk_space::Snapshot& a, const disk_space::Snapshot& b) {
  return a.capacity_bytes == b.capacity_bytes && a.used_bytes == b.used_bytes &&
         a.live_allocations == b.live_allocations &&
         a.successful_allocations == b.successful_allocations &&
         a.successful_releases == b.successful_releases &&
         a.total_allocated_bytes == b.total_allocated_bytes &&
         a.total_released_bytes == b.total_released_bytes;
}

bool same_records(const std::vector<Record>& a, const std::vector<Record>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i].first_block != b[i].first_block || a[i].block_count != b[i].block_count) {
      return false;
    }
  }
  return true;
}

void require_rejected(const Scenario& scenario, const std::string& what) {
  Allocator allocator(capacity);
  std::vector<Record> live;
  bool rejected = false;
  try {
    (void)run_until_full(allocator, scenario, 1, live);
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  require(rejected, what + ": not rejected with std::invalid_argument");
}

void malformed_input_is_rejected() {
  require_rejected({"p = 0.5", {{1, 1, 1.0}}, 0.5}, "release probability 0.5");
  require_rejected({"p < 0", {{1, 1, 1.0}}, -0.1}, "negative release probability");
  require_rejected({"no bands", {}, 0.3}, "empty size mix");
  require_rejected({"zero blocks", {{0, 4, 1.0}}, 0.3}, "band starting at 0 blocks");
  require_rejected({"min > max", {{8, 4, 1.0}}, 0.3}, "inverted band");
  require_rejected({"above 4 MiB", {{1, 1025, 1.0}}, 0.3}, "band above 1024 blocks");
  require_rejected({"zero weight", {{1, 4, 0.0}}, 0.3}, "zero weight");

  Allocator used(capacity);
  require(used.allocate(block_size_bytes).has_value(), "setup allocation failed");
  std::vector<Record> live;
  bool rejected = false;
  try {
    (void)run_until_full(used, uniform, 1, live);
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  require(rejected, "non-empty allocator: not rejected");
}

void stops_at_first_failure() {
  for (const auto* scenario : {&uniform, &bimodal, &fixed}) {
    Allocator allocator(capacity);
    std::vector<Record> live;
    const auto result = run_until_full(allocator, *scenario, 7, live);
    const auto& name = scenario->name;
    // The reported request is the one that failed: a whole number of blocks from the mix.
    require(result.failed_request_bytes % block_size_bytes == 0 &&
                in_some_band(*scenario, result.failed_request_bytes / block_size_bytes),
            name + ": failed request size is not from the size mix");
    // The failing request really did not fit anywhere.
    require(result.failed_request_bytes > result.largest_free_extent_bytes,
            name + ": failed request would have fit");
    // Nothing ran after the failure: the reported state is the current state.
    require(same_snapshot(result.at_full, allocator.snapshot()), name + ": state moved on");
    require(result.largest_free_extent_bytes == allocator.largest_free_extent_bytes(),
            name + ": largest free extent moved on");
    require(!allocator.allocate(result.failed_request_bytes).has_value(),
            name + ": failed request succeeds when retried");
  }

  // With one fixed size, the failing request size is known exactly.
  Allocator allocator(capacity);
  std::vector<Record> live;
  const auto result = run_until_full(allocator, fixed, 7, live);
  require(result.failed_request_bytes == 256 * block_size_bytes,
          "fixed 1 MiB: failed request is not 1 MiB");
}

void records_are_exact() {
  for (const auto* scenario : {&uniform, &bimodal}) {
    Allocator allocator(capacity);
    std::vector<Record> live;
    const auto result = run_until_full(allocator, *scenario, 11, live);
    const auto& name = scenario->name;

    std::uint64_t record_bytes = 0;
    for (const auto& record : live) {
      require(in_some_band(*scenario, record.block_count),
              name + ": request size outside every band");
      record_bytes += record.block_count * block_size_bytes;
    }
    require(live.size() == result.at_full.live_allocations, name + ": record count wrong");
    require(record_bytes == result.at_full.used_bytes, name + ": record sizes do not sum to used");
    require(result.record_bytes == live.capacity() * sizeof(Record),
            name + ": record memory is not the reserved capacity");

    // Every record is a live, exact extent: all release, and nothing is left.
    for (const auto& record : live) {
      require(allocator
                  .release({record.first_block * block_size_bytes,
                            record.block_count * block_size_bytes})
                  .has_value(),
              name + ": a record did not release");
    }
    require(allocator.snapshot().used_bytes == 0, name + ": space left after releasing records");
    require(allocator.largest_free_extent_bytes() == capacity, name + ": space not contiguous");
  }
}

void accounting_is_consistent() {
  Allocator allocator(capacity);
  std::vector<Record> live;
  const auto result = run_until_full(allocator, uniform, 3, live);
  const auto& state = result.at_full;
  require(state.capacity_bytes == capacity, "capacity wrong");
  require(state.total_allocated_bytes >= state.used_bytes, "lifetime total below used");
  require(state.successful_releases > 0, "p = 0.3 workload never deleted");
  const auto expected = static_cast<double>(state.used_bytes) / static_cast<double>(capacity);
  require(result.utilization() == expected, "utilization is not used / capacity");
  require(result.utilization() > 0.0 && result.utilization() <= 1.0, "utilization out of range");
}

void same_seed_same_run() {
  Allocator first(capacity);
  Allocator second(capacity);
  Allocator other(capacity);
  std::vector<Record> first_live;
  std::vector<Record> second_live;
  std::vector<Record> other_live;
  const auto a = run_until_full(first, bimodal, 42, first_live);
  const auto b = run_until_full(second, bimodal, 42, second_live);
  (void)run_until_full(other, bimodal, 43, other_live);  // only its records are compared
  require(same_snapshot(a.at_full, b.at_full) && same_records(first_live, second_live) &&
              a.failed_request_bytes == b.failed_request_bytes,
          "same seed produced different runs");
  require(!same_records(first_live, other_live), "different seeds produced identical runs");
}

// With p = 0 every write stays live, so live records sample the size mix directly.
// Expected share of 1024-block requests is 10%; ignoring weights would give 50%.
void size_mix_follows_weights() {
  Allocator allocator(4 * capacity);  // ~600 records: share is 0.10 +- 0.012
  std::vector<Record> live;
  (void)run_until_full(allocator, {"bimodal, p = 0", bimodal.sizes, 0.0}, 9, live);
  std::size_t large = 0;
  for (const auto& record : live) {
    large += record.block_count == 1024 ? 1 : 0;
  }
  const auto share = static_cast<double>(large) / static_cast<double>(live.size());
  require(share > 0.06 && share < 0.14,
          "share of 1024-block requests is " + std::to_string(share) + ", expected about 0.10");
}

// Mean growth per step is (1 - 2p) blocks for 1-block requests, so the
// lifetime total at full is about (1 - p) / (1 - 2p) capacities: 3 for p = 0.4.
void release_probability_drives_churn() {
  Allocator no_churn(capacity);
  std::vector<Record> live;
  const auto fill = run_until_full(no_churn, {"p = 0", {{1, 1, 1.0}}, 0.0}, 5, live);
  require(fill.at_full.successful_releases == 0, "p = 0 deleted something");
  require(fill.at_full.total_allocated_bytes == capacity, "p = 0 did not fill exactly once");

  Allocator churn(capacity);
  const auto result = run_until_full(churn, {"p = 0.4", {{1, 1, 1.0}}, 0.4}, 5, live);
  require(result.utilization() == 1.0, "1-block requests must fill every block");
  const auto ratio =
      static_cast<double>(result.at_full.total_allocated_bytes) / static_cast<double>(capacity);
  require(ratio > 0.93 * churn_factor(0.4) && ratio < 1.07 * churn_factor(0.4),
          "p = 0.4 lifetime total is " + std::to_string(ratio) + " capacities, expected about 3");
}

// Floating point: 0.6 / 0.2 is not exactly 3, so compare with a tolerance.
bool near(double actual, double expected) { return std::abs(actual - expected) < 1e-9; }

void churn_factor_matches_formula() {
  require(near(churn_factor(0.0), 1.0), "no deletes: total equals used");
  require(near(churn_factor(0.25), 1.5), "p = 0.25: expected 1.5");
  require(near(churn_factor(0.4), 3.0), "p = 0.4: expected 3");
  require(near(churn_factor(0.49), 25.5), "p = 0.49: expected 25.5");
}

// The named scenarios from the design run, stay in their size mix, and at least
// one is predicted to allocate more than 10 capacities before it fills.
void standard_scenarios_are_runnable() {
  const auto& scenarios = disk_space::workload::standard_scenarios();
  std::vector<std::string> names;
  bool some_exceed_ten = false;
  for (const auto& scenario : scenarios) {
    names.push_back(scenario.name);
    some_exceed_ten = some_exceed_ten || churn_factor(scenario.release_probability) > 10.0;
    Allocator allocator(capacity);
    std::vector<Record> live;
    const auto result = run_until_full(allocator, scenario, 1, live);
    require(in_some_band(scenario, result.failed_request_bytes / block_size_bytes),
            scenario.name + ": failed request outside its size mix");
  }
  const std::vector<std::string> expected{"fixed-1m", "small", "large", "uniform", "bimodal"};
  require(names == expected, "standard scenario names or order changed");
  require(some_exceed_ten, "no scenario is predicted to exceed 10 capacities");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"malformed input is rejected", malformed_input_is_rejected},
      {"stops at first failure", stops_at_first_failure},
      {"records are exact", records_are_exact},
      {"accounting is consistent", accounting_is_consistent},
      {"same seed, same run", same_seed_same_run},
      {"size mix follows weights", size_mix_follows_weights},
      {"release probability drives churn", release_probability_drives_churn},
      {"churn factor matches formula", churn_factor_matches_formula},
      {"standard scenarios are runnable", standard_scenarios_are_runnable},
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
