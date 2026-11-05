// Throughput of the single-mutex allocator under 1..N threads.
// A 64 GiB allocator is prefilled to ~50 % with uniform 1..1024-block extents,
// shared round-robin among the threads; then each thread performs a fixed number
// of operations, releasing one of its own extents or allocating, with equal odds,
// so usage stays near 50 %.
//
//   thread_scaling [--ops-per-thread N]

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <disk_space/sharded_allocator.hpp>
#include <format>
#include <iostream>
#include <memory>
#include <random>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;

constexpr std::uint64_t capacity = std::uint64_t{64} << 30;

template <typename Target>
void run_ops(Target& allocator, std::vector<Extent>& live, std::uint64_t ops, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> size(1, 1024);
  std::bernoulli_distribution release(0.5);
  for (std::uint64_t i = 0; i < ops; ++i) {
    if (!live.empty() && release(rng)) {
      const auto index = std::uniform_int_distribution<std::size_t>(0, live.size() - 1)(rng);
      (void)allocator.release(live[index]);
      live[index] = live.back();
      live.pop_back();
    } else if (const auto extent = allocator.allocate(size(rng) * block_size_bytes)) {
      live.push_back(*extent);
    }
  }
}

template <typename Target>
double measure_shared(Target& allocator, unsigned threads, std::uint64_t ops_per_thread) {
  std::vector<std::vector<Extent>> live(threads);
  std::mt19937_64 rng(1);
  std::uniform_int_distribution<std::uint64_t> size(1, 1024);
  for (std::size_t i = 0; allocator.snapshot().used_bytes < capacity / 2; ++i) {
    if (const auto extent = allocator.allocate(size(rng) * block_size_bytes)) {
      live[i % threads].push_back(*extent);
    }
  }

  const auto start = std::chrono::steady_clock::now();
  std::vector<std::thread> workers;
  for (unsigned t = 0; t < threads; ++t) {
    workers.emplace_back(run_ops<Target>, std::ref(allocator), std::ref(live[t]), ops_per_thread,
                         100 + t);
  }
  for (auto& worker : workers) {
    worker.join();
  }
  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
  return static_cast<double>(threads * ops_per_thread) / elapsed.count() / 1e6;
}

// Control: the same total capacity split into one private allocator per thread,
// so threads share no data and no lock. This is the ceiling for pooling or
// sharding, and shows how much of the shared case's slowdown comes from sharing.
double measure_independent(unsigned threads, std::uint64_t ops_per_thread) {
  std::vector<std::unique_ptr<Allocator>> allocators;
  std::vector<std::vector<Extent>> live(threads);
  std::mt19937_64 rng(1);
  std::uniform_int_distribution<std::uint64_t> size(1, 1024);
  for (unsigned t = 0; t < threads; ++t) {
    allocators.push_back(std::make_unique<Allocator>(capacity / threads));
    while (allocators[t]->snapshot().used_bytes < capacity / threads / 2) {
      if (const auto extent = allocators[t]->allocate(size(rng) * block_size_bytes)) {
        live[t].push_back(*extent);
      }
    }
  }

  const auto start = std::chrono::steady_clock::now();
  std::vector<std::thread> workers;
  for (unsigned t = 0; t < threads; ++t) {
    workers.emplace_back(run_ops<Allocator>, std::ref(*allocators[t]), std::ref(live[t]),
                         ops_per_thread, 100 + t);
  }
  for (auto& worker : workers) {
    worker.join();
  }
  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
  return static_cast<double>(threads * ops_per_thread) / elapsed.count() / 1e6;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t ops_per_thread = 1'000'000;
  if (argc == 3 && std::string_view(argv[1]) == "--ops-per-thread") {
    const std::string_view text = argv[2];
    std::from_chars(text.data(), text.data() + text.size(), ops_per_thread);
  } else if (argc != 1) {
    std::cerr << "usage: thread_scaling [--ops-per-thread N]\n";
    return 2;
  }
  std::cout << std::format("64 GiB at ~50 % use, {} ops per thread, hardware threads: {}\n",
                           ops_per_thread, std::thread::hardware_concurrency());
  std::cout << "total Mops/s; shared = one allocator and one lock for all threads,\n"
               "sharded = ShardedAllocator with 16 shards, private = one allocator per\n"
               "thread over 1/N of the space (no sharing at all)\n";
  std::cout << std::format("{:>7} {:>10} {:>10} {:>10}\n", "threads", "shared", "sharded",
                           "private");
  for (const unsigned threads : {1U, 2U, 4U, 8U}) {
    Allocator single(capacity);
    disk_space::ShardedAllocator sharded(capacity, 16);
    const auto shared = measure_shared(single, threads, ops_per_thread);
    const auto split = measure_shared(sharded, threads, ops_per_thread);
    const auto independent = measure_independent(threads, ops_per_thread);
    std::cout << std::format("{:>7} {:>10.2f} {:>10.2f} {:>10.2f}\n", threads, shared, split,
                             independent);
    std::cout.flush();
  }
}
