#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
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

  // ---- Size classes (good fit) ----
  // A free run's class keeps the top 5 bits of its length, capped at 1024 blocks:
  // lengths 1..31 get one class each (0..30), each power-of-two range from 32 to
  // 1023 splits into 16 classes (31..110), and 1024 or more is class 111.
  static constexpr std::size_t size_class_count = 112;
  using ClassSet = std::bitset<size_class_count>;
  static constexpr std::uint64_t class_cap_blocks = 1024;

  static constexpr std::size_t size_class(std::uint64_t length) {
    length = std::min(length, class_cap_blocks);                          // 1..1024
    const auto width = static_cast<std::size_t>(std::bit_width(length));  // 1..11
    if (width <= 5) {
      return length - 1;  // exact classes for 1..31
    }
    // 16 classes per power of two: the 4 bits after the leading 1 pick one.
    // Example: 45 = 0b101101, width 6 -> sub = 0b0110 = 6 -> class 31 + 0 * 16 + 6 = 37.
    const auto sub = (length >> (width - 5)) & 0xF;
    return 31 + (width - 6) * 16 + sub;
  }

  // Smallest length in a class (the inverse of size_class at class boundaries).
  static constexpr std::uint64_t class_min(std::size_t size_class) {
    if (size_class < 31) {
      return size_class + 1;
    }
    const auto octave = (size_class - 31) / 16;  // 0 means lengths 32..63
    const auto sub = (size_class - 31) % 16;
    return (16 + sub) << (octave + 1);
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
  // True iff every block in the range is free.
  [[nodiscard]] bool is_free(std::uint64_t first_block, std::uint64_t count) const;
  // Geometry rule shared by release and the reservation calls: positive, 4 KiB
  // aligned, at most 4 MiB, inside capacity, checked without overflow.
  [[nodiscard]] bool valid_extent(Extent extent) const;
  // Marks the range used in L0, then refreshes its summaries. Range must be entirely free.
  void mark_used(std::uint64_t first_block, std::uint64_t count);
  // Marks the range free in L0, then refreshes its summaries. Range must be entirely used.
  void mark_free(std::uint64_t first_block, std::uint64_t count);

  // Read-only walk over all blocks in address order, using L2/L1 to skip whole
  // regions and groups. Tells the sink about every free stretch with
  // sink.extend(first, count), which returns true to stop the walk, and about
  // every used stretch with sink.reset(). Returns true iff the sink stopped it.
  // Caller holds mutex after construction. Defined in allocator.cpp.
  template <typename Sink>
  bool walk_free_space(Sink& sink) const;

  // Calls visit(start_block) for each free run that starts in this group, in
  // ascending order, until visit returns true. A run belongs only to the group of
  // its first block. Defined in allocator.cpp.
  template <typename Visit>
  void for_each_run_start(std::size_t group, Visit visit) const;

  // Classes of the free runs that start in this group. Run lengths are measured up
  // to 1024 blocks, so a run may be followed into later groups.
  [[nodiscard]] ClassSet group_classes(std::size_t group) const;

  // Size-class index maintenance. refresh_summaries calls refresh_classes, so every
  // L0 change updates the index under the same lock.
  // A change to blocks [first, first + count) can only alter runs that start in
  // [first - 1023, first + count]: a run starting further left that reaches `first`
  // is at least 1024 blocks long before and after, so its class (111) is unchanged.
  void refresh_classes(std::uint64_t first_block, std::uint64_t count);
  void refresh_group_classes(std::size_t group);
  void set_group_class(std::size_t size_class, std::size_t group, bool present);
  // Lowest group >= from_group holding a run start of this class, if any.
  [[nodiscard]] std::optional<std::size_t> next_group_with_class(std::size_t size_class,
                                                                 std::size_t from_group) const;

  // Consecutive free blocks starting at first_block, counting at most cap.
  [[nodiscard]] std::uint64_t free_run_length(std::uint64_t first_block, std::uint64_t cap) const;

  // Good fit over the size-class index. First, the lowest-address run in n's own
  // class that is at least n long (that class can also hold shorter runs); else the
  // lowest-address run in the smallest non-empty larger class, all of whose runs
  // fit. Fails only if no free run of n blocks exists anywhere.
  // Read-only; caller holds mutex.
  [[nodiscard]] std::optional<std::uint64_t> find_good_fit(std::uint64_t needed_blocks) const;

  // Marks a found run used and counts the allocation. Caller holds mutex.
  Extent commit_allocation(std::uint64_t first_block, std::uint64_t needed_blocks);
  // Good fit, committed only if the chosen run's class is <= max_class. Caller holds mutex.
  std::optional<Extent> allocate_if_class_at_most(std::uint64_t needed_blocks,
                                                  std::size_t max_class);

  const std::uint64_t block_count;
  mutable std::mutex mutex;
  std::vector<std::uint64_t> l0;
  std::vector<std::uint64_t> l1;
  std::vector<std::uint64_t> l2;

  // ---- Size-class index: which groups hold a free-run start of each class ----
  // class_groups[c * class_words + w], bit b: a class-c run starts in group 64w + b.
  // class_summary[c * summary_words + s], bit b: class_groups word 64s + b of class c
  // is nonzero, so the lowest such group is found without scanning empty words.
  // class_group_count[c]: groups whose class-c bit is set (zero means class empty).
  const std::size_t group_count;
  const std::size_t class_words;
  const std::size_t summary_words;
  std::vector<std::uint64_t> class_groups;
  std::vector<std::uint64_t> class_summary;
  std::array<std::uint64_t, size_class_count> class_group_count{};
  // Classes with count > 0, published for lock-free readers (ShardedAllocator).
  // Written under mutex only when a count changes between 0 and 1, so it changes
  // far less often than allocations happen. Readers treat it as a hint: every
  // decision based on it is re-checked under the mutex before committing.
  std::array<std::atomic<std::uint64_t>, 2> published_classes{};

  std::uint64_t successful_allocations = 0;
  std::uint64_t successful_releases = 0;
  std::uint64_t total_allocated_bytes = 0;
  std::uint64_t total_released_bytes = 0;
  std::uint64_t reserved_bytes = 0;
  std::size_t metadata_bytes = 0;
};

}  // namespace disk_space
