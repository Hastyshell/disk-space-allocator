#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>

#include "allocator_impl.hpp"

namespace disk_space {
namespace {

// Bit layout used throughout: block b lives in l0[b / 64] at bit b % 64.
// Bit 0 is the least significant bit and the lowest address in that word.
// Example: block 130 -> l0[2], bit 2 (130 = 2 * 64 + 2).

// 0xFFFF'FFFF'FFFF'FFFF: all 64 bits set, so all 64 blocks are free.
constexpr auto all_free_word = std::numeric_limits<std::uint64_t>::max();

// Ceiling division: 70 blocks need 70 / 64 = 1, plus 1 for the remainder 6, so 2 words.
constexpr std::uint64_t divide_round_up(std::uint64_t value, std::uint64_t divisor) {
  return value / divisor + (value % divisor != 0);
}

std::uint64_t checked_block_count(std::uint64_t capacity_bytes) {
  if (capacity_bytes == 0 || capacity_bytes > default_capacity_bytes ||
      capacity_bytes % block_size_bytes != 0) {
    throw std::invalid_argument("capacity must be a positive 4 KiB multiple, at most 1 TiB");
  }
  return capacity_bytes / block_size_bytes;
}

}  // namespace

Allocator::Impl::Impl(std::uint64_t capacity_bytes)
    : block_count(checked_block_count(capacity_bytes)),
      l0(divide_round_up(block_count, bits_per_word), 0),
      l1(divide_round_up(block_count, blocks_per_l1_group * l1_entries_per_word), 0),
      l2(divide_round_up(block_count, blocks_per_l2_region * bits_per_word), 0),
      group_count(divide_round_up(block_count, blocks_per_l1_group)),
      class_words(divide_round_up(group_count, bits_per_word)),
      summary_words(divide_round_up(class_words, bits_per_word)),
      class_groups(size_class_count * class_words, 0),
      class_summary(size_class_count * summary_words, 0) {
  const auto full_words = block_count / bits_per_word;
  std::fill_n(l0.begin(), full_words, all_free_word);

  const auto tail_bits = block_count % bits_per_word;
  if (tail_bits != 0) {
    // The remaining bits describe no real blocks and must stay unavailable.
    // (1 << k) - 1 sets exactly the low k bits. For k = 6:
    //   1 << 6 = 0b1000000, minus 1 = 0b0111111 = 0x3f -> blocks 0..5 of this word free.
    l0[full_words] = (std::uint64_t{1} << tail_bits) - 1;
  }

  rebuild_summaries();

  metadata_bytes = sizeof(Allocator) + sizeof(Impl) +
                   (l0.capacity() + l1.capacity() + l2.capacity() + class_groups.capacity() +
                    class_summary.capacity()) *
                       sizeof(std::uint64_t);
}

void Allocator::Impl::refresh_l1(std::size_t group_index) {
  const auto first_word = group_index * l0_words_per_l1_group;
  const auto end_word = std::min(first_word + l0_words_per_l1_group, l0.size());
  bool has_free = false;
  bool entirely_free = end_word - first_word == l0_words_per_l1_group;
  // A whole word compares at once: != 0 means at least one of its 64 blocks is free,
  // == all_free_word means all 64 are free. No per-bit loop is needed.
  for (auto word = first_word; word < end_word; ++word) {
    has_free = has_free || l0[word] != 0;
    entirely_free = entirely_free && l0[word] == all_free_word;
  }

  auto state = L1State::partial;
  if (!has_free) {
    state = L1State::unavailable;
  } else if (entirely_free) {
    state = L1State::free;
  }
  // Overwrite only this group's 2 bits; the other 31 entries in the word stay intact.
  // With shift = 2 (8-bit view):
  //   mask           = 0b0000'1100   which bits we own
  //   word & ~mask   = clears bits 2..3, keeps the rest
  //   state << shift = 0b11 -> 0b0000'1100, written into the cleared slot by |
  const auto [word_index, shift] = l1_position(group_index);
  const auto mask = std::uint64_t{0b11} << shift;
  l1[word_index] = (l1[word_index] & ~mask) | (static_cast<std::uint64_t>(state) << shift);
}

void Allocator::Impl::refresh_l2(std::size_t region_index) {
  const auto first_word = region_index * l1_words_per_l2_region;
  const auto end_word = std::min(first_word + l1_words_per_l2_region, l1.size());
  // An L1 word is nonzero iff some entry is not 00 (unavailable), i.e. has a free block.
  bool has_free = false;
  for (auto word = first_word; word < end_word && !has_free; ++word) {
    has_free = l1[word] != 0;
  }

  // Single-bit set/clear: |= mask turns the bit on, &= ~mask turns it off,
  // and every other bit is unchanged either way.
  const auto word_index = region_index / bits_per_word;
  const auto mask = std::uint64_t{1} << (region_index % bits_per_word);
  if (has_free) {
    l2[word_index] |= mask;
  } else {
    l2[word_index] &= ~mask;
  }
}

// Bottom-up: L1 is computed from L0, so all touched L1 entries come before any L2 bit.
// A range of at most 1024 blocks touches at most 3 groups and 2 regions.
void Allocator::Impl::refresh_summaries(std::uint64_t first_block, std::uint64_t count) {
  const auto last_block = first_block + count - 1;
  for (auto group = first_block / blocks_per_l1_group; group <= last_block / blocks_per_l1_group;
       ++group) {
    refresh_l1(group);
  }
  for (auto region = first_block / blocks_per_l2_region;
       region <= last_block / blocks_per_l2_region; ++region) {
    refresh_l2(region);
  }
  refresh_classes(first_block, count);
}

void Allocator::Impl::rebuild_summaries() { refresh_summaries(0, block_count); }

namespace {

// Bits [first_bit, first_bit + count) of one word. Requires 1 <= count <= 64 - first_bit.
// Example: first_bit = 2, count = 3 -> (1 << 3) - 1 = 0b111, << 2 = 0b0001'1100.
constexpr std::uint64_t word_mask(std::uint64_t first_bit, std::uint64_t count) {
  // 1 << 64 is undefined behavior in C++, so a full word is spelled out.
  const auto low_bits = count == 64 ? all_free_word : (std::uint64_t{1} << count) - 1;
  return low_bits << first_bit;
}

// Splits blocks [first_block, +count) into one (L0 word index, mask) pair per word.
// Only the first and last words can be partial; e.g. blocks [60, 70) become
// (word 0, bits 60..63) and then (word 1, bits 0..5).
template <typename Visit>
void for_each_l0_segment(std::uint64_t first_block, std::uint64_t count, Visit visit) {
  constexpr std::uint64_t word_bits = std::numeric_limits<std::uint64_t>::digits;  // 64
  const auto end_block = first_block + count;
  for (auto block = first_block; block < end_block;) {
    const auto bit = block % word_bits;
    const auto take = std::min(word_bits - bit, end_block - block);
    visit(block / word_bits, word_mask(bit, take));
    block += take;
  }
}

}  // namespace

bool Allocator::Impl::is_free(std::uint64_t first_block, std::uint64_t count) const {
  bool free = true;
  for_each_l0_segment(first_block, count, [&](std::uint64_t word, std::uint64_t mask) {
    free = free && (l0[word] & mask) == mask;  // every selected bit is 1: all free
  });
  return free;
}

bool Allocator::Impl::is_used(std::uint64_t first_block, std::uint64_t count) const {
  bool used = true;
  for_each_l0_segment(first_block, count, [&](std::uint64_t word, std::uint64_t mask) {
    used = used && (l0[word] & mask) == 0;  // every selected bit is 0: all used
  });
  return used;
}

void Allocator::Impl::mark_used(std::uint64_t first_block, std::uint64_t count) {
  for_each_l0_segment(first_block, count, [&](std::uint64_t word, std::uint64_t mask) {
    l0[word] &= ~mask;  // clear just these bits
  });
  refresh_summaries(first_block, count);
}

void Allocator::Impl::mark_free(std::uint64_t first_block, std::uint64_t count) {
  for_each_l0_segment(first_block, count, [&](std::uint64_t word, std::uint64_t mask) {
    l0[word] |= mask;  // set just these bits
  });
  refresh_summaries(first_block, count);
}

std::uint64_t Allocator::Impl::free_run_length(std::uint64_t first_block, std::uint64_t cap) const {
  std::uint64_t length = 0;
  for (auto block = first_block; length < cap && block < block_count;) {
    const std::uint64_t bit = block % bits_per_word;
    // countr_one of the shifted word: free blocks from here to the next used block
    // or the end of this word (shifted-in high bits are 0).
    const auto ones = static_cast<std::uint64_t>(std::countr_one(l0[block / bits_per_word] >> bit));
    length += ones;
    block += ones;
    if (bit + ones < bits_per_word) {
      break;  // stopped at a used block (or a padding bit past capacity)
    }
  }
  return std::min(length, cap);
}

template <typename Visit>
void Allocator::Impl::for_each_run_start(std::size_t group, Visit visit) const {
  const auto first_word = group * l0_words_per_l1_group;
  const auto end_word = std::min(first_word + l0_words_per_l1_group, l0.size());
  for (auto word = first_word; word < end_word; ++word) {
    const auto free = l0[word];
    // Bit j of `before` says whether block j - 1 is free; bit 0 comes from the
    // previous word's top bit. A run starts where a block is free and `before` is not.
    // Example (8-bit view): free = 0111'0110 -> before = 1110'1100 -> starts = 0001'0010.
    const auto before = (free << 1) | (word == 0 ? 0 : l0[word - 1] >> 63);
    // starts &= starts - 1 clears the lowest set bit, visiting each start once.
    for (auto starts = free & ~before; starts != 0; starts &= starts - 1) {
      if (visit(word * bits_per_word + static_cast<std::uint64_t>(std::countr_zero(starts)))) {
        return;
      }
    }
  }
}

Allocator::Impl::ClassSet Allocator::Impl::group_classes(std::size_t group) const {
  // Compile-time checks of the class rule at its boundaries.
  static_assert(size_class(1) == 0 && size_class(31) == 30);
  static_assert(size_class(32) == 31 && size_class(1023) == 110);
  static_assert(size_class(1024) == 111 && size_class(5000) == 111);
  static_assert(class_min(111) == 1024 && class_min(46) == 62);

  ClassSet classes;
  for_each_run_start(group, [&](std::uint64_t start) {
    classes.set(size_class(free_run_length(start, class_cap_blocks)));
    return false;
  });
  return classes;
}

void Allocator::Impl::refresh_classes(std::uint64_t first_block, std::uint64_t count) {
  const auto from = first_block >= class_cap_blocks - 1 ? first_block - (class_cap_blocks - 1) : 0;
  const auto last = std::min(first_block + count, block_count - 1);
  for (auto group = from / blocks_per_l1_group; group <= last / blocks_per_l1_group; ++group) {
    refresh_group_classes(group);
  }
}

void Allocator::Impl::refresh_group_classes(std::size_t group) {
  const auto classes = group_classes(group);
  for (std::size_t c = 0; c < size_class_count; ++c) {
    set_group_class(c, group, classes.test(c));
  }
}

void Allocator::Impl::set_group_class(std::size_t size_class, std::size_t group, bool present) {
  auto& word = class_groups[size_class * class_words + group / bits_per_word];
  const auto bit = std::uint64_t{1} << (group % bits_per_word);
  if (((word & bit) != 0) == present) {
    return;  // unchanged: the common case for most classes
  }
  auto& published = published_classes[size_class / bits_per_word];
  const auto class_bit = std::uint64_t{1} << (size_class % bits_per_word);
  if (present) {
    word |= bit;
    if (++class_group_count[size_class] == 1) {
      published.fetch_or(class_bit, std::memory_order_relaxed);
    }
  } else {
    word &= ~bit;
    if (--class_group_count[size_class] == 0) {
      published.fetch_and(~class_bit, std::memory_order_relaxed);
    }
  }
  // Keep the summary bit equal to "this class word is nonzero".
  const auto word_index = group / bits_per_word;
  auto& summary = class_summary[size_class * summary_words + word_index / bits_per_word];
  const auto summary_bit = std::uint64_t{1} << (word_index % bits_per_word);
  summary = word != 0 ? summary | summary_bit : summary & ~summary_bit;
}

std::optional<std::size_t> Allocator::Impl::next_group_with_class(std::size_t size_class,
                                                                  std::size_t from_group) const {
  if (from_group >= group_count) {
    return std::nullopt;
  }
  const auto* words = &class_groups[size_class * class_words];
  const auto* summary = &class_summary[size_class * summary_words];
  // Same word as from_group: mask off the groups below it.
  auto word_index = from_group / bits_per_word;
  const auto here = words[word_index] & (~std::uint64_t{0} << (from_group % bits_per_word));
  if (here != 0) {
    return word_index * bits_per_word + static_cast<std::size_t>(std::countr_zero(here));
  }
  // Later words: the summary says which are nonzero.
  ++word_index;
  if (word_index >= class_words) {
    return std::nullopt;
  }
  auto summary_index = word_index / bits_per_word;
  auto pending = summary[summary_index] & (~std::uint64_t{0} << (word_index % bits_per_word));
  for (;;) {
    if (pending != 0) {
      const auto hit =
          summary_index * bits_per_word + static_cast<std::size_t>(std::countr_zero(pending));
      return hit * bits_per_word + static_cast<std::size_t>(std::countr_zero(words[hit]));
    }
    if (++summary_index >= summary_words) {
      return std::nullopt;
    }
    pending = summary[summary_index];
  }
}

namespace {

// Walks one L0 word from bit 0 (lowest address) upward, one same-value run at a time.
// Bits shifted in from above are zero, so a run never reads past bit 63.
//
// Example (8-bit view), word = 0b1110'0011, needed = 3:
//   bit 0: rest = 1110'0011, low bit 1, countr_one = 2 -> extend(0, 2), length 2
//   bit 2: rest =   11'1000, low bit 0, countr_zero = 3 -> reset, skip to bit 5
//   bit 5: rest =       111, low bit 1, countr_one = 3 -> extend(5, 3), length 3: found at 5
template <typename Sink>
bool scan_l0_word(std::uint64_t word, std::uint64_t first_block, Sink& run) {
  int bit = 0;
  while (bit < 64) {
    // Slide the unread part down so the current block sits at bit 0.
    const auto rest = word >> bit;
    // & 1 keeps only bit 0: is the current block free?
    if ((rest & 1) == 0) {
      run.reset();
      // countr_zero: number of consecutive 0 bits from bit 0 = used blocks to skip.
      bit += std::countr_zero(rest);  // 64 when rest == 0: ends the loop
      continue;
    }
    // countr_one: number of consecutive 1 bits from bit 0 = free blocks in this run.
    const auto ones = std::countr_one(rest);
    if (run.extend(first_block + static_cast<std::uint64_t>(bit), ones)) {
      return true;
    }
    bit += ones;
  }
  return false;
}

}  // namespace

template <typename Sink>
bool Allocator::Impl::walk_free_space(Sink& run) const {
  const std::size_t group_count = divide_round_up(block_count, blocks_per_l1_group);
  const std::size_t region_count = divide_round_up(block_count, blocks_per_l2_region);

  for (std::size_t region = 0; region < region_count; ++region) {
    // Read one bit: shift region's bit down to bit 0, then & 1 discards the others.
    if (((l2[region / bits_per_word] >> (region % bits_per_word)) & 1) == 0) {
      run.reset();  // Nothing free anywhere in this 512 MiB region.
      continue;
    }
    const auto first_group = region * l1_groups_per_l2_region;
    const auto end_group = std::min(first_group + l1_groups_per_l2_region, group_count);
    for (auto group = first_group; group < end_group; ++group) {
      const auto [word_index, shift] = l1_position(group);
      // Read two bits: shift this group's entry down to bits 0..1, & 0b11 keeps just them.
      const auto state = static_cast<L1State>((l1[word_index] >> shift) & 0b11);
      const auto group_first_block = group * blocks_per_l1_group;
      if (state == L1State::free) {
        if (run.extend(group_first_block, blocks_per_l1_group)) {
          return true;
        }
      } else if (state == L1State::partial) {
        // Partial says nothing about run lengths, so inspect its L0 words.
        const auto first_word = group * l0_words_per_l1_group;
        const auto end_word = std::min(first_word + l0_words_per_l1_group, l0.size());
        for (auto word = first_word; word < end_word; ++word) {
          if (scan_l0_word(l0[word], word * bits_per_word, run)) {
            return true;
          }
        }
      } else {
        run.reset();  // unavailable: every block in the group is used.
      }
    }
  }
  return false;
}

namespace {

// Sink for walk_free_space: remembers the longest run seen; never stops the walk.
class LongestRun {
 public:
  bool extend(std::uint64_t, std::uint64_t count) {
    length_ += count;
    longest_ = std::max(longest_, length_);
    return false;  // must see the whole address range
  }
  void reset() { length_ = 0; }
  [[nodiscard]] std::uint64_t longest() const { return longest_; }

 private:
  std::uint64_t length_ = 0;
  std::uint64_t longest_ = 0;
};

}  // namespace

std::uint64_t Allocator::largest_free_extent_bytes() const {
  std::lock_guard lock(impl_->mutex);
  LongestRun run;
  impl_->walk_free_space(run);
  return run.longest() * block_size_bytes;
}

std::optional<std::uint64_t> Allocator::Impl::find_good_fit(std::uint64_t needed_blocks) const {
  // Lowest-address run start in `group` whose class is `size_class` and whose
  // length (capped at 1024) is at least `min_length`.
  const auto first_in_group = [&](std::size_t group, std::size_t size_class,
                                  std::uint64_t min_length) {
    std::optional<std::uint64_t> found;
    for_each_run_start(group, [&](std::uint64_t start) {
      const auto length = free_run_length(start, class_cap_blocks);
      if (Impl::size_class(length) == size_class && length >= min_length) {
        found = start;
        return true;
      }
      return false;
    });
    return found;
  };

  // 1. n's own class: members may be shorter than n, so check lengths, in address order.
  const auto own = size_class(needed_blocks);
  if (class_group_count[own] != 0) {
    for (auto group = next_group_with_class(own, 0); group;
         group = next_group_with_class(own, *group + 1)) {
      if (const auto start = first_in_group(*group, own, needed_blocks)) {
        return start;
      }
    }
  }
  // 2. Every class above n's own starts above n, so any member fits: take the
  //    smallest non-empty class and its lowest-address run.
  for (auto c = own + 1; c < size_class_count; ++c) {
    if (class_group_count[c] != 0) {
      return first_in_group(*next_group_with_class(c, 0), c, 0);
    }
  }
  return std::nullopt;
}

Allocator::Allocator(std::uint64_t capacity_bytes)
    : impl_(std::make_unique<Impl>(capacity_bytes)) {}

Allocator::~Allocator() = default;

Extent Allocator::Impl::commit_allocation(std::uint64_t first_block, std::uint64_t needed_blocks) {
  mark_used(first_block, needed_blocks);
  ++successful_allocations;
  total_allocated_bytes += needed_blocks * block_size_bytes;
  return Extent{.offset_bytes = first_block * block_size_bytes,
                .size_bytes = needed_blocks * block_size_bytes};
}

std::expected<Extent, AllocationError> Allocator::allocate(std::uint64_t size_bytes) {
  // Validated before locking: invalid input never touches shared state.
  if (size_bytes == 0 || size_bytes % block_size_bytes != 0 || size_bytes > max_request_bytes) {
    return std::unexpected(AllocationError::invalid_size);
  }
  const auto needed_blocks = size_bytes / block_size_bytes;

  // One lock covers search and commit, so no other call can take the range in between.
  std::lock_guard lock(impl_->mutex);
  // Search is read-only: on failure, nothing has been changed.
  const auto first_block = impl_->find_good_fit(needed_blocks);
  if (!first_block) {
    return std::unexpected(AllocationError::no_contiguous_space);
  }
  return impl_->commit_allocation(*first_block, needed_blocks);
}

std::expected<Extent, AllocationError> Allocator::reserve(std::uint64_t size_bytes) {
  if (!impl_->valid_extent({0, size_bytes})) {
    return std::unexpected(AllocationError::invalid_size);
  }
  const auto needed_blocks = size_bytes / block_size_bytes;
  std::lock_guard lock(impl_->mutex);
  const auto first_block = impl_->find_good_fit(needed_blocks);
  if (!first_block) {
    return std::unexpected(AllocationError::no_contiguous_space);
  }
  impl_->mark_used(*first_block, needed_blocks);
  impl_->reserved_bytes += size_bytes;
  return Extent{*first_block * block_size_bytes, size_bytes};
}

std::expected<Extent, AllocationError> Allocator::reserve_at(std::uint64_t offset_bytes,
                                                             std::uint64_t size_bytes) {
  if (!impl_->valid_extent({offset_bytes, size_bytes})) {
    return std::unexpected(AllocationError::invalid_size);
  }
  const auto first_block = offset_bytes / block_size_bytes;
  const auto count = size_bytes / block_size_bytes;
  std::lock_guard lock(impl_->mutex);
  if (!impl_->is_free(first_block, count)) {
    return std::unexpected(AllocationError::no_contiguous_space);
  }
  impl_->mark_used(first_block, count);
  impl_->reserved_bytes += size_bytes;
  return Extent{offset_bytes, size_bytes};
}

std::expected<Extent, AllocationError> Allocator::reserve_up_to(std::uint64_t offset_bytes,
                                                                std::uint64_t min_bytes,
                                                                std::uint64_t max_bytes) {
  if (min_bytes > max_bytes || !impl_->valid_extent({offset_bytes, min_bytes}) ||
      !impl_->valid_extent({0, max_bytes})) {
    return std::unexpected(AllocationError::invalid_size);
  }
  const auto first_block = offset_bytes / block_size_bytes;
  std::lock_guard lock(impl_->mutex);
  // free_run_length stops at a used block or at capacity, and at the cap.
  const auto run = impl_->free_run_length(first_block, max_bytes / block_size_bytes);
  if (run < min_bytes / block_size_bytes) {
    return std::unexpected(AllocationError::no_contiguous_space);
  }
  impl_->mark_used(first_block, run);
  impl_->reserved_bytes += run * block_size_bytes;
  return Extent{offset_bytes, run * block_size_bytes};
}

std::expected<Extent, AllocationError> Allocator::allocate_from(Extent& window,
                                                                std::uint64_t size_bytes) {
  if (!impl_->valid_extent({0, size_bytes})) {
    return std::unexpected(AllocationError::invalid_size);
  }
  // The piece is the front of the window; the window must cover it.
  const Extent piece{window.offset_bytes, size_bytes};
  if (size_bytes > window.size_bytes || !impl_->valid_extent(piece)) {
    return std::unexpected(AllocationError::invalid_reservation);
  }
  const auto first_block = piece.offset_bytes / block_size_bytes;
  const auto count = size_bytes / block_size_bytes;
  std::lock_guard lock(impl_->mutex);
  // Reserved blocks are marked used in L0. Free blocks, or more than is reserved
  // in total, cannot be a reservation. (Allocated data is indistinguishable from a
  // reservation in L0; as with release, the caller vouches for ownership.)
  if (!impl_->is_used(first_block, count) || impl_->reserved_bytes < size_bytes) {
    return std::unexpected(AllocationError::invalid_reservation);
  }
  impl_->reserved_bytes -= size_bytes;
  ++impl_->successful_allocations;
  impl_->total_allocated_bytes += size_bytes;
  window.offset_bytes += size_bytes;
  window.size_bytes -= size_bytes;
  return piece;
}

std::expected<void, ReleaseError> Allocator::release_reservation(Extent window) {
  if (!impl_->valid_extent(window)) {
    return std::unexpected(ReleaseError::invalid_extent);
  }
  const auto first_block = window.offset_bytes / block_size_bytes;
  const auto count = window.size_bytes / block_size_bytes;
  std::lock_guard lock(impl_->mutex);
  if (!impl_->is_used(first_block, count) || impl_->reserved_bytes < window.size_bytes) {
    return std::unexpected(ReleaseError::invalid_extent);
  }
  impl_->mark_free(first_block, count);
  impl_->reserved_bytes -= window.size_bytes;
  return {};
}

std::size_t Allocator::request_class(std::uint64_t size_bytes) {
  return Impl::size_class(size_bytes / block_size_bytes);
}

std::size_t Allocator::guaranteed_class(std::uint64_t size_bytes) {
  const auto blocks = size_bytes / block_size_bytes;
  const auto own = Impl::size_class(blocks);
  // Every run in a class whose minimum is >= blocks fits; the own class only
  // qualifies when its minimum is exactly the request.
  return Impl::class_min(own) == blocks ? own : own + 1;
}

std::optional<std::size_t> Allocator::published_class_at_least(std::size_t from) const {
  for (auto word = from / 64; word < impl_->published_classes.size(); ++word) {
    auto bits = impl_->published_classes[word].load(std::memory_order_relaxed);
    if (word == from / 64) {
      bits &= ~std::uint64_t{0} << (from % 64);
    }
    if (bits != 0) {
      return word * 64 + static_cast<std::size_t>(std::countr_zero(bits));
    }
  }
  return std::nullopt;
}

std::optional<std::size_t> Allocator::good_fit_class(std::uint64_t size_bytes) const {
  std::lock_guard lock(impl_->mutex);
  const auto first_block = impl_->find_good_fit(size_bytes / block_size_bytes);
  if (!first_block) {
    return std::nullopt;
  }
  return Impl::size_class(impl_->free_run_length(*first_block, Impl::class_cap_blocks));
}

std::optional<Extent> Allocator::allocate_if_class_at_most(std::uint64_t size_bytes,
                                                           std::size_t max_class) {
  std::lock_guard lock(impl_->mutex);
  return impl_->allocate_if_class_at_most(size_bytes / block_size_bytes, max_class);
}

std::optional<Extent> Allocator::try_allocate_if_class_at_most(std::uint64_t size_bytes,
                                                               std::size_t max_class) {
  std::unique_lock lock(impl_->mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return std::nullopt;
  }
  return impl_->allocate_if_class_at_most(size_bytes / block_size_bytes, max_class);
}

std::optional<Extent> Allocator::Impl::allocate_if_class_at_most(std::uint64_t needed_blocks,
                                                                 std::size_t max_class) {
  const auto first_block = find_good_fit(needed_blocks);
  if (!first_block || size_class(free_run_length(*first_block, class_cap_blocks)) > max_class) {
    return std::nullopt;
  }
  return commit_allocation(*first_block, needed_blocks);
}

bool Allocator::Impl::valid_extent(Extent extent) const {
  const auto capacity_bytes = block_count * block_size_bytes;
  const auto [offset, size] = extent;
  return size != 0 && size % block_size_bytes == 0 && size <= max_request_bytes &&
         offset % block_size_bytes == 0 && offset < capacity_bytes &&
         // Subtraction form: offset < capacity here, so it never wraps, and unlike
         // offset + size it stays overflow-free even if the checks above are reordered.
         size <= capacity_bytes - offset;
}

std::expected<void, ReleaseError> Allocator::release(Extent extent) {
  // Geometry is validated before locking: block_count never changes after construction.
  if (!impl_->valid_extent(extent)) {
    return std::unexpected(ReleaseError::invalid_extent);
  }
  const auto first_block = extent.offset_bytes / block_size_bytes;
  const auto count = extent.size_bytes / block_size_bytes;

  std::lock_guard lock(impl_->mutex);
  // A free block inside means a double release or a range never allocated.
  // Checked over the whole range before changing anything.
  if (!impl_->is_used(first_block, count)) {
    return std::unexpected(ReleaseError::invalid_extent);
  }
  impl_->mark_free(first_block, count);
  ++impl_->successful_releases;
  impl_->total_released_bytes += extent.size_bytes;
  return {};
}

Snapshot Allocator::snapshot() const {
  std::lock_guard lock(impl_->mutex);
  return Snapshot{
      .capacity_bytes = impl_->block_count * block_size_bytes,
      .used_bytes = impl_->total_allocated_bytes - impl_->total_released_bytes,
      .live_allocations = impl_->successful_allocations - impl_->successful_releases,
      .successful_allocations = impl_->successful_allocations,
      .successful_releases = impl_->successful_releases,
      .total_allocated_bytes = impl_->total_allocated_bytes,
      .total_released_bytes = impl_->total_released_bytes,
      .metadata_bytes = impl_->metadata_bytes,
      .peak_metadata_bytes = impl_->metadata_bytes,
      .reserved_bytes = impl_->reserved_bytes,
  };
}

}  // namespace disk_space
