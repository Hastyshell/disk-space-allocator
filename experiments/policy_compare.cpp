// Compares placement policies on the standard scenarios: the real allocator
// (good fit, 112 classes) against simulated policies. Every policy sees the same
// request/delete sequence per seed, so differences are paired. The simulator's
// own112 must equal the allocator column exactly.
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

// One column of the report: the real allocator, or the simulator with a policy.
struct Contender {
  const char* name;
  std::optional<Policy> policy;  // nullopt: the real Allocator (good fit, 112 classes)
  unsigned class_sub_bits = 2;
};

Sample run(const Contender& contender, const Scenario& scenario, std::uint64_t capacity,
           std::uint64_t seed) {
  std::vector<Record> live;
  if (!contender.policy) {
    disk_space::Allocator allocator(capacity);
    return {disk_space::workload::run_until_full(allocator, scenario, seed, live).utilization(), 0};
  }
  ExtentSim sim(capacity, *contender.policy, contender.class_sub_bits);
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

  // Pure TLSF search (only classes whose members all fit) measured far below first
  // fit (4 GiB: 75-79% for small/large/uniform with 11 classes), so the report keeps
  // the own-class variants. More classes approach best fit; exact lengths equal it.
  const std::vector<Contender> contenders{
      {"allocator", std::nullopt},
      {"best", Policy::best_fit},
      {"own11", Policy::good_fit_own_class, 0},   // 11 power-of-two classes
      {"own36", Policy::good_fit_own_class, 2},   // exact below 8, then 4 per power of 2
      {"own64", Policy::good_fit_own_class, 3},   // exact below 16, then 8 per power of 2
      {"own112", Policy::good_fit_own_class, 4},  // exact below 32, then 16 per power of 2
  };
  constexpr std::size_t best = 1;

  std::cout << std::format(
      "capacity {} GiB, seeds 1..{}\n"
      "utilization % at the first failure (mean), then the worst seed's gap to best fit\n",
      capacity_gib, seeds);
  std::cout << std::format("{:<9}", "scenario");
  for (const auto& contender : contenders) {
    std::cout << std::format(" {:>10}", contender.name);
  }
  std::cout << std::format("   {:>12}\n", "free extents");

  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    std::vector<double> sum(contenders.size(), 0.0);
    std::vector<double> worst_gap(contenders.size(), 0.0);  // most negative (x - best)
    std::size_t extents_max = 0;
    for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
      std::vector<Sample> samples;
      for (const auto& contender : contenders) {
        samples.push_back(run(contender, scenario, capacity, seed));
      }
      for (std::size_t i = 0; i < contenders.size(); ++i) {
        sum[i] += samples[i].utilization;
        worst_gap[i] =
            std::min(worst_gap[i], 100 * (samples[i].utilization - samples[best].utilization));
        extents_max = std::max(extents_max, samples[i].free_extents);
      }
    }
    std::cout << std::format("{:<9}", scenario.name);
    for (const auto total : sum) {
      std::cout << std::format(" {:>10.3f}", 100 * total / static_cast<double>(seeds));
    }
    std::cout << std::format("   {:>12}\n{:<9}", extents_max, "  gap");
    for (const auto gap : worst_gap) {
      std::cout << std::format(" {:>+10.3f}", gap);
    }
    std::cout << '\n';
    std::cout.flush();
  }
}
