#pragma once

#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <mutex>
#include <optional>
#include <vector>

namespace disk_space {

struct Allocator::Impl {
  static constexpr std::size_t bits_per_word = 64;
  static constexpr std::size_t l0_words_per_l1_group = 8;
  static constexpr std::size_t bits_per_l1_entry = 2;
  static constexpr std::size_t l1_entries_per_word = bits_per_word / bits_per_l1_entry;
  static constexpr std::size_t l1_words_per_l2_region = 8;
  static constexpr std::size_t blocks_per_l1_group = bits_per_word * l0_words_per_l1_group;
  static constexpr std::size_t l1_groups_per_l2_region =
      l1_entries_per_word * l1_words_per_l2_region;
  static constexpr std::size_t blocks_per_l2_region = blocks_per_l1_group * l1_groups_per_l2_region;

  enum class L1State : std::uint64_t {
    unavailable = 0b00,
    partial = 0b01,
    free = 0b11,
  };

  // Where one group's 2-bit L1 entry lives. Shared by reader and writer.
  // One L1 word packs 32 entries; entry k occupies bits [2k, 2k+1].
  // Example: group 33 -> word 33 / 32 = 1, shift (33 % 32) * 2 = 2, so bits 2..3 of l1[1].
  struct L1Position {
    std::size_t word;
    std::size_t shift;
  };
  static constexpr L1Position l1_position(std::size_t group_index) {
    return {group_index / l1_entries_per_word,
            (group_index % l1_entries_per_word) * bits_per_l1_entry};
  }

  explicit Impl(std::uint64_t capacity_bytes);

  // Construction is unpublished. Later callers must hold mutex when updating.
  void refresh_l1(std::size_t group_index);
  void refresh_l2(std::size_t region_index);
  // Recomputes the L1 entries, then the L2 bits, covering blocks [first_block, +count).
  void refresh_summaries(std::uint64_t first_block, std::uint64_t count);
  // Recomputes every L1 entry from L0, then every L2 bit from L1.
  void rebuild_summaries();

  // Range helpers over blocks [first_block, +count). Precondition: in bounds, count >= 1.
  // True iff every block in the range is used.
  [[nodiscard]] bool is_used(std::uint64_t first_block, std::uint64_t count) const;
  // Marks the range used in L0, then refreshes its summaries. Range must be entirely free.
  void mark_used(std::uint64_t first_block, std::uint64_t count);
  // Marks the range free in L0, then refreshes its summaries. Range must be entirely used.
  void mark_free(std::uint64_t first_block, std::uint64_t count);

  // Read-only walk over blocks [first_block, end_block) in address order, using
  // L2/L1 to skip whole regions and groups. Blocks outside the range count as used.
  // Tells the sink about every free stretch with sink.extend(first, count), which
  // returns true to stop the walk, and about every used stretch with sink.reset().
  // Returns true iff the sink stopped it. Requires end_block <= block_count.
  // Caller holds mutex after construction. Defined in allocator.cpp.
  template <typename Sink>
  bool walk_free_space(Sink& sink, std::uint64_t first_block, std::uint64_t end_block) const;

  // Next fit: the lowest block index >= cursor that starts needed_blocks consecutive
  // free blocks; if none, the lowest such index < cursor. cursor = 0 is first fit.
  // Fails only if no fit exists anywhere. Read-only; caller holds mutex.
  [[nodiscard]] std::optional<std::uint64_t> find_next_fit(std::uint64_t needed_blocks,
                                                           std::uint64_t cursor) const;

  const std::uint64_t block_count;
  mutable std::mutex mutex;
  std::vector<std::uint64_t> l0;
  std::vector<std::uint64_t> l1;
  std::vector<std::uint64_t> l2;

  // Next-fit position: where the previous allocation ended (0 after the last block).
  std::uint64_t cursor = 0;

  std::uint64_t successful_allocations = 0;
  std::uint64_t successful_releases = 0;
  std::uint64_t total_allocated_bytes = 0;
  std::uint64_t total_released_bytes = 0;
  std::size_t metadata_bytes = 0;
};

}  // namespace disk_space
