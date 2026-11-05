// Preallocation for interleaved sequential writers. K files are open at once; each
// step appends 4-64 KiB to a random open file (so writers interleave finely),
// closes files that reach their size (1-64 MiB) and opens new ones, and with a
// small probability deletes a random closed file. Runs until the first append
// that fails even after every open file returned its window ("full").
//
//   preallocation_compare [--capacity-gib G] [--streams K] [--seed N]

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <disk_space/append_stream.hpp>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <string_view>
#include <vector>

namespace {

using disk_space::Allocator;
using disk_space::AppendStream;
using disk_space::block_size_bytes;
using disk_space::Extent;

constexpr double delete_probability = 0.0007;  // usage grows ~2.7 blocks per step

struct File {
  std::vector<Extent> pieces;
  std::uint64_t target_blocks = 0;
  std::uint64_t written_blocks = 0;
};

struct Outcome {
  double utilization;
  std::uint64_t failed_kib;   // the request that found no space
  std::uint64_t largest_kib;  // largest free run at that moment
  double total_gib;
  std::uint64_t closed_files;
  double fragments_per_file;
  double mib_per_fragment;
  double seconds;
};

std::uint64_t fragments(const std::vector<Extent>& pieces) {
  std::uint64_t runs = 0;
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    if (i == 0 || pieces[i].offset_bytes != pieces[i - 1].offset_bytes + pieces[i - 1].size_bytes) {
      ++runs;
    }
  }
  return runs;
}

Outcome run(std::uint64_t capacity, std::size_t streams, std::uint64_t window_bytes,
            std::uint64_t seed) {
  Allocator allocator(capacity);
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<std::uint64_t> file_blocks(256, 16384);  // 1-64 MiB
  std::uniform_int_distribution<std::uint64_t> append_blocks(1, 16);     // 4-64 KiB
  std::uniform_int_distribution<std::size_t> pick_stream(0, streams - 1);
  std::bernoulli_distribution delete_now(delete_probability);

  std::vector<std::unique_ptr<AppendStream>> writer(streams);
  std::vector<File> open(streams);
  const auto start_file = [&](std::size_t k) {
    writer[k] = std::make_unique<AppendStream>(allocator, window_bytes);
    open[k] = File{{}, file_blocks(rng), 0};
  };
  for (std::size_t k = 0; k < streams; ++k) {
    start_file(k);
  }
  std::vector<File> closed;
  std::uint64_t closed_files = 0;
  std::uint64_t closed_fragments = 0;
  std::uint64_t closed_blocks = 0;
  std::uint64_t failed_blocks = 0;

  const auto begin = std::chrono::steady_clock::now();
  for (;;) {
    if (!closed.empty() && delete_now(rng)) {
      const auto index = std::uniform_int_distribution<std::size_t>(0, closed.size() - 1)(rng);
      for (const auto& piece : closed[index].pieces) {
        (void)allocator.release(piece);
      }
      closed[index] = std::move(closed.back());
      closed.pop_back();
      continue;
    }
    const auto k = pick_stream(rng);
    auto& file = open[k];
    const auto blocks = std::min(append_blocks(rng), file.target_blocks - file.written_blocks);
    auto piece = writer[k]->append(blocks * block_size_bytes);
    if (!piece) {
      // Reservations may be holding the only space left: return every window and
      // retry once. Failing then means no free run of this size exists.
      for (auto& w : writer) {
        w->close();
      }
      piece = writer[k]->append(blocks * block_size_bytes);
      if (!piece) {
        failed_blocks = blocks;
        break;
      }
    }
    file.pieces.push_back(*piece);
    file.written_blocks += blocks;
    if (file.written_blocks == file.target_blocks) {
      ++closed_files;
      closed_fragments += fragments(file.pieces);
      closed_blocks += file.written_blocks;
      writer[k]->close();
      closed.push_back(std::move(file));
      start_file(k);
    }
  }
  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - begin;

  // Measure at the failure point with all windows returned (reserved space is
  // neither used nor available to others, so it would distort utilization).
  for (auto& w : writer) {
    w->close();
  }
  const auto s = allocator.snapshot();
  return Outcome{
      .utilization = static_cast<double>(s.used_bytes) / static_cast<double>(capacity),
      .failed_kib = failed_blocks * block_size_bytes / 1024,
      .largest_kib = allocator.largest_free_extent_bytes() / 1024,
      .total_gib = static_cast<double>(s.total_allocated_bytes) / static_cast<double>(1ULL << 30),
      .closed_files = closed_files,
      .fragments_per_file =
          static_cast<double>(closed_fragments) / static_cast<double>(closed_files),
      .mib_per_fragment = static_cast<double>(closed_blocks * block_size_bytes) /
                          static_cast<double>(closed_fragments) / (1 << 20),
      .seconds = elapsed.count(),
  };
}

std::optional<std::uint64_t> parse_uint(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t capacity_gib = 16;
  std::uint64_t streams = 64;
  std::uint64_t seed = 1;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string_view flag = argv[i];
    const auto value = parse_uint(argv[i + 1]);
    if (!value || *value == 0) {
      std::cerr << "usage: preallocation_compare [--capacity-gib G] [--streams K] [--seed N]\n";
      return 2;
    }
    if (flag == "--capacity-gib" && *value <= 1024) {
      capacity_gib = *value;
    } else if (flag == "--streams") {
      streams = *value;
    } else if (flag == "--seed") {
      seed = *value;
    } else {
      std::cerr << "usage: preallocation_compare [--capacity-gib G] [--streams K] [--seed N]\n";
      return 2;
    }
  }
  std::cout << std::format(
      "capacity {} GiB, {} interleaved writers, files 1-64 MiB, appends 4-64 KiB, seed {}\n",
      capacity_gib, streams, seed);
  std::cout << std::format("{:>10} {:>8} {:>9} {:>11} {:>10} {:>9} {:>13} {:>13} {:>8}\n", "window",
                           "util%", "fail KiB", "largest KiB", "total GiB", "files",
                           "fragments/file", "MiB/fragment", "seconds");
  for (const std::uint64_t window_kib : {0, 256, 1024, 4096}) {
    const auto o = run(capacity_gib << 30, streams, window_kib * 1024, seed);
    std::cout << std::format(
        "{:>7} KiB {:>8.3f} {:>9} {:>11} {:>10.1f} {:>9} {:>13.1f} {:>13.2f} {:>8.1f}\n",
        window_kib, 100 * o.utilization, o.failed_kib, o.largest_kib, o.total_gib, o.closed_files,
        o.fragments_per_file, o.mib_per_fragment, o.seconds);
    std::cout.flush();
  }
}
