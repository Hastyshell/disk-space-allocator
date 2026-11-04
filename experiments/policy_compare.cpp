// Compares placement policies on the standard scenarios: the real allocator
// (first fit) against the simulator's best fit and next fit. Every policy sees
// the same request/delete sequence per seed, so differences are paired.
//
//   policy_compare [--capacity-gib G] [--seeds N]

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <format>
#include <iostream>
#include <optional>
#include <string_view>
#include <vector>

#include "extent_sim.hpp"
#include "workload.hpp"

namespace {

using disk_space::experiments::ExtentSim;
using disk_space::experiments::Policy;
using disk_space::workload::Record;
using disk_space::workload::Scenario;

std::optional<std::uint64_t> parse_uint(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

struct Sample {
  double utilization;
  std::size_t free_extents;  // simulator only: what an extent tree would have to store
};

Sample run_real(const Scenario& scenario, std::uint64_t capacity, std::uint64_t seed) {
  disk_space::Allocator allocator(capacity);
  std::vector<Record> live;
  return {disk_space::workload::run_until_full(allocator, scenario, seed, live).utilization(), 0};
}

Sample run_sim(const Scenario& scenario, std::uint64_t capacity, std::uint64_t seed,
               Policy policy) {
  ExtentSim sim(capacity, policy);
  std::vector<Record> live;
  const auto result = disk_space::workload::run_until_full(sim, scenario, seed, live);
  return {result.utilization(), sim.free_extent_count()};
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t capacity_gib = 4;
  std::uint64_t seeds = 5;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string_view flag = argv[i];
    const auto value = parse_uint(argv[i + 1]);
    if (!value || *value == 0 || (flag != "--capacity-gib" && flag != "--seeds")) {
      std::cerr << "usage: policy_compare [--capacity-gib G] [--seeds N]\n";
      return 2;
    }
    (flag == "--capacity-gib" ? capacity_gib : seeds) = *value;
  }
  const auto capacity = capacity_gib << 30;

  std::cout << std::format("capacity {} GiB, seeds 1..{}; utilization % at the first failure\n",
                           capacity_gib, seeds);
  std::cout << std::format("{:<9} {:>9} {:>9} {:>9}   {:>22}   {:>13}\n", "scenario", "first",
                           "best", "next", "best - first: mean [min, max]", "free extents");
  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    double first_sum = 0;
    double best_sum = 0;
    double next_sum = 0;
    double diff_min = 1e9;
    double diff_max = -1e9;
    std::size_t extents_max = 0;
    for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
      const auto first = run_real(scenario, capacity, seed);
      const auto best = run_sim(scenario, capacity, seed, Policy::best_fit);
      const auto next = run_sim(scenario, capacity, seed, Policy::next_fit);
      first_sum += first.utilization;
      best_sum += best.utilization;
      next_sum += next.utilization;
      const auto diff = 100 * (best.utilization - first.utilization);
      diff_min = std::min(diff_min, diff);
      diff_max = std::max(diff_max, diff);
      extents_max = std::max({extents_max, best.free_extents, next.free_extents});
    }
    const auto n = static_cast<double>(seeds);
    std::cout << std::format(
        "{:<9} {:>9.3f} {:>9.3f} {:>9.3f}   {:>+8.3f} [{:+.3f}, {:+.3f}]   {:>13}\n", scenario.name,
        100 * first_sum / n, 100 * best_sum / n, 100 * next_sum / n,
        100 * (best_sum - first_sum) / n, diff_min, diff_max, extents_max);
    std::cout.flush();
  }
}
