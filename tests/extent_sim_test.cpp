#include "extent_sim.hpp"

#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "workload.hpp"

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::experiments::ExtentSim;
using disk_space::experiments::Policy;
using disk_space::workload::Record;
using disk_space::workload::run_until_full;

constexpr std::uint64_t capacity = 64 * 1024 * 1024;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// The simulator is trusted only if its first fit reproduces the real allocator
// exactly: same state at full, same failing request, same address for every record.
void first_fit_matches_allocator() {
  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    for (std::uint64_t seed = 1; seed <= 3; ++seed) {
      const auto at = scenario.name + " seed " + std::to_string(seed);
      Allocator real(capacity);
      ExtentSim sim(capacity, Policy::first_fit);
      std::vector<Record> real_live;
      std::vector<Record> sim_live;
      const auto a = run_until_full(real, scenario, seed, real_live);
      const auto b = run_until_full(sim, scenario, seed, sim_live);
      require(a.at_full.used_bytes == b.at_full.used_bytes &&
                  a.at_full.total_allocated_bytes == b.at_full.total_allocated_bytes &&
                  a.at_full.successful_releases == b.at_full.successful_releases,
              at + ": state at full differs");
      require(a.failed_request_bytes == b.failed_request_bytes, at + ": failing request differs");
      require(a.largest_free_extent_bytes == b.largest_free_extent_bytes,
              at + ": largest free extent differs");
      require(real_live.size() == sim_live.size(), at + ": record count differs");
      for (std::size_t i = 0; i < real_live.size(); ++i) {
        require(real_live[i].first_block == sim_live[i].first_block &&
                    real_live[i].block_count == sim_live[i].block_count,
                at + ": record " + std::to_string(i) + " placed differently");
      }
    }
  }
}

std::uint64_t allocate_blocks(ExtentSim& sim, std::uint64_t n) {
  const auto extent = sim.allocate(n * block_size_bytes);
  require(extent.has_value(), "setup allocation failed");
  return extent->offset_bytes / block_size_bytes;
}

// Holes of 3 blocks at [0, 3) and 1 block at [4, 5); a 1-block request separates
// the policies: first fit takes block 0, best fit takes the exact 1-block hole.
void policies_choose_differently() {
  for (const auto policy : {Policy::first_fit, Policy::best_fit, Policy::next_fit}) {
    ExtentSim sim(9 * block_size_bytes, policy);
    const auto a = allocate_blocks(sim, 3);  // [0, 3)
    allocate_blocks(sim, 1);                 // [3, 4)
    const auto c = allocate_blocks(sim, 1);  // [4, 5)
    allocate_blocks(sim, 1);                 // [5, 6); 3 blocks remain at [6, 9)
    require(sim.release({a * block_size_bytes, 3 * block_size_bytes}).has_value(), "release a");
    require(sim.release({c * block_size_bytes, block_size_bytes}).has_value(), "release c");
    require(sim.free_extent_count() == 3, "expected free extents [0,3) [4,5) [6,9)");

    const auto chosen = allocate_blocks(sim, 1);
    const std::uint64_t expected = policy == Policy::first_fit  ? 0
                                   : policy == Policy::best_fit ? 4
                                                                : 6;  // next fit: after [5, 6)
    require(chosen == expected, "policy " + std::to_string(static_cast<int>(policy)) +
                                    " chose block " + std::to_string(chosen));
  }
}

void release_merges_and_rejects_overlap() {
  ExtentSim sim(8 * block_size_bytes, Policy::first_fit);
  const auto a = allocate_blocks(sim, 2);  // [0, 2)
  const auto b = allocate_blocks(sim, 2);  // [2, 4)
  require(sim.release({b * block_size_bytes, 2 * block_size_bytes}).has_value(), "release b");
  require(sim.free_extent_count() == 1, "[2, 4) should merge with [4, 8)");
  require(!sim.release({b * block_size_bytes, 2 * block_size_bytes}).has_value(),
          "double release accepted");
  require(sim.release({a * block_size_bytes, 2 * block_size_bytes}).has_value(), "release a");
  require(sim.free_extent_count() == 1 && sim.largest_free_extent_bytes() == 8 * block_size_bytes,
          "everything should merge back into one extent");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"first fit matches allocator", first_fit_matches_allocator},
      {"policies choose differently", policies_choose_differently},
      {"release merges and rejects overlap", release_merges_and_rejects_overlap},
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
