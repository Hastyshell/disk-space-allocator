// Runs the standard scenarios until the first failed allocation and prints one
// row per scenario. Single-threaded, so the state at "full" is exact.
//
//   workload_runner [--scenario NAME|all] [--seed N] [--capacity-gib G] [--shards N]

#include <sys/resource.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <disk_space/sharded_allocator.hpp>
#include <exception>
#include <format>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "workload.hpp"

namespace {

using disk_space::workload::Scenario;

struct Options {
  std::string scenario = "all";
  std::uint64_t seed = 1;
  std::uint64_t capacity_gib = 1024;
  std::uint64_t shards = 1;  // 1: plain Allocator; more: ShardedAllocator
};

constexpr std::string_view usage =
    "usage: workload_runner [--scenario NAME|all] [--seed N] [--capacity-gib G] [--shards N]\n"
    "  scenarios: fixed-1m small large uniform bimodal (default: all)\n"
    "  capacity:  1..1024 GiB (default: 1024 = 1 TiB)\n";

std::optional<std::uint64_t> parse_uint(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

// Parses once at the boundary; returns nullopt for anything malformed.
std::optional<Options> parse_options(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view flag = argv[i];
    if (i + 1 == argc) {
      return std::nullopt;  // every flag takes a value
    }
    const std::string_view value = argv[++i];
    if (flag == "--scenario") {
      options.scenario = value;
    } else if (flag == "--seed") {
      const auto seed = parse_uint(value);
      if (!seed) {
        return std::nullopt;
      }
      options.seed = *seed;
    } else if (flag == "--capacity-gib") {
      const auto gib = parse_uint(value);
      if (!gib || *gib < 1 || *gib > 1024) {
        return std::nullopt;
      }
      options.capacity_gib = *gib;
    } else if (flag == "--shards") {
      const auto shards = parse_uint(value);
      if (!shards || *shards < 1 || *shards > 1024) {
        return std::nullopt;
      }
      options.shards = *shards;
    } else {
      return std::nullopt;
    }
  }
  return options;
}

std::vector<const Scenario*> select_scenarios(std::string_view name) {
  std::vector<const Scenario*> selected;
  for (const auto& scenario : disk_space::workload::standard_scenarios()) {
    if (name == "all" || name == scenario.name) {
      selected.push_back(&scenario);
    }
  }
  return selected;
}

// Process high-water mark from the OS, not an estimate. ru_maxrss is in bytes
// on macOS and in KiB on Linux.
std::uint64_t peak_rss_bytes() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
  return static_cast<std::uint64_t>(usage.ru_maxrss);
#else
  return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
#endif
}

constexpr double kib = 1024.0;
constexpr double mib = kib * 1024;
constexpr double tib = mib * 1024 * 1024;

double as(double unit, std::uint64_t bytes) { return static_cast<double>(bytes) / unit; }

void print_header() {
  std::cout << std::format(
      "{:<9} {:>5} {:>7} {:>9} {:>14} {:>11} {:>11} {:>9} {:>11} {:>9} {:>9} {:>9} {:>8} "
      "{:>7}\n",
      "scenario", "p", "util%", "total", "total/used", "allocs", "releases", "fail KiB",
      "largest KiB", "meta MiB", "rec MiB", "RSS MiB", "seconds", "Mops/s");
}

template <typename Target>
void run_on(Target& allocator, const Scenario& scenario, const Options& options) {
  std::vector<disk_space::workload::Record> live;

  const auto start = std::chrono::steady_clock::now();
  const auto result = disk_space::workload::run_until_full(allocator, scenario, options.seed, live);
  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;

  const auto& s = result.at_full;
  const auto ops = s.successful_allocations + s.successful_releases + 1;  // + the failed one
  const auto measured = as(static_cast<double>(s.used_bytes), s.total_allocated_bytes);
  const auto predicted = disk_space::workload::churn_factor(scenario.release_probability);
  std::cout << std::format(
      "{:<9} {:>5.2f} {:>7.3f} {:>5.2f} TiB {:>6.2f} ({:>5.2f}) {:>11} {:>11} {:>9.0f} {:>11.0f} "
      "{:>9.1f} {:>9.1f} {:>9.1f} {:>8.1f} {:>7.2f}\n",
      scenario.name, scenario.release_probability, 100 * result.utilization(),
      as(tib, s.total_allocated_bytes), measured, predicted, s.successful_allocations,
      s.successful_releases, as(kib, result.failed_request_bytes),
      as(kib, result.largest_free_extent_bytes), as(mib, s.metadata_bytes),
      as(mib, result.record_bytes), as(mib, peak_rss_bytes()), elapsed.count(),
      static_cast<double>(ops) / elapsed.count() / 1e6);
}

void run_one(const Scenario& scenario, const Options& options) {
  const auto capacity = options.capacity_gib << 30;
  if (options.shards == 1) {
    disk_space::Allocator allocator(capacity);
    run_on(allocator, scenario, options);
  } else {
    disk_space::ShardedAllocator allocator(capacity, options.shards);
    run_on(allocator, scenario, options);
  }
}

}  // namespace

int main(int argc, char** argv) {
  const auto options = parse_options(argc, argv);
  if (!options) {
    std::cerr << usage;
    return 2;
  }
  const auto scenarios = select_scenarios(options->scenario);
  if (scenarios.empty()) {
    std::cerr << "unknown scenario: " << options->scenario << '\n' << usage;
    return 2;
  }

  std::cout << std::format("capacity {} GiB, seed {}, shards {}\n", options->capacity_gib,
                           options->seed, options->shards);
  std::cout << "total/used: measured (predicted by (1 - p) / (1 - 2p)); "
               "RSS: process peak so far\n";
  print_header();
  try {
    for (const auto* scenario : scenarios) {
      run_one(*scenario, *options);
      std::cout.flush();
    }
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
