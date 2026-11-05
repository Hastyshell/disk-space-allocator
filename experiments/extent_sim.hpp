#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <expected>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace disk_space::experiments {

enum class Policy {
  first_fit,  // lowest address that fits (what Allocator does)
  next_fit,   // first fit starting at the end of the previous allocation, wrapping once
  best_fit,   // smallest free extent that fits; lowest address among equal sizes
  // Size classes keep only the top (1 + class_sub_bits) bits of a length, capped at
  // 1024 blocks. sub_bits 0, 2, 3, 4 give 11, 36, 64, 112 classes
  // (sub_bits 0: 1, 2, 4, ..., 1024; sub_bits 2: 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, ...).
  good_fit,            // TLSF: lowest address in the smallest class whose members all fit
  good_fit_own_class,  // first the lowest fitting extent in n's own class, then as good_fit
};

// Reference simulator for comparing placement policies, not a production allocator.
// Free space is an address-ordered map of extents plus a size-ordered index, so
// its memory grows with the number of free extents (see free_extent_count()).
// best fit is O(log E); first and next fit walk the map, O(E).
// Offers the operations run_until_full needs, with Allocator's results.
class ExtentSim {
 public:
  ExtentSim(std::uint64_t capacity_bytes, Policy policy, unsigned class_sub_bits = 2)
      : blocks_(capacity_bytes / block_size_bytes),
        policy_(policy),
        class_sub_bits_(class_sub_bits) {
    insert_free(0, blocks_);
  }

  // Starts from an arbitrary layout (true = free), e.g. to compare one search.
  ExtentSim(const std::vector<bool>& free_blocks, Policy policy, unsigned class_sub_bits = 2)
      : blocks_(free_blocks.size()), policy_(policy), class_sub_bits_(class_sub_bits) {
    for (std::uint64_t block = 0; block < blocks_;) {
      if (!free_blocks[block]) {
        ++block;
        continue;
      }
      const auto start = block;
      while (block < blocks_ && free_blocks[block]) {
        ++block;
      }
      insert_free(start, block - start);
    }
  }

  // The start the policy would pick for n blocks, without allocating.
  [[nodiscard]] std::optional<std::uint64_t> choose(std::uint64_t n) const { return pick(n); }

  std::expected<Extent, AllocationError> allocate(std::uint64_t size_bytes) {
    if (size_bytes == 0 || size_bytes % block_size_bytes != 0 || size_bytes > max_request_bytes) {
      return std::unexpected(AllocationError::invalid_size);
    }
    const auto n = size_bytes / block_size_bytes;
    const auto start = pick(n);
    if (!start) {
      return std::unexpected(AllocationError::no_contiguous_space);
    }
    take(*start, n);
    cursor_ = *start + n == blocks_ ? 0 : *start + n;
    ++allocations_;
    allocated_bytes_ += size_bytes;
    return Extent{*start * block_size_bytes, size_bytes};
  }

  // The workload loop is a trusted caller; only overlap with free space is checked.
  std::expected<void, ReleaseError> release(Extent extent) {
    const auto first = extent.offset_bytes / block_size_bytes;
    const auto n = extent.size_bytes / block_size_bytes;
    if (n == 0 || overlaps_free(first, n)) {
      return std::unexpected(ReleaseError::invalid_extent);
    }
    insert_merged(first, n);
    ++releases_;
    released_bytes_ += extent.size_bytes;
    return {};
  }

  [[nodiscard]] Snapshot snapshot() const {
    return Snapshot{
        .capacity_bytes = blocks_ * block_size_bytes,
        .used_bytes = allocated_bytes_ - released_bytes_,
        .live_allocations = allocations_ - releases_,
        .successful_allocations = allocations_,
        .successful_releases = releases_,
        .total_allocated_bytes = allocated_bytes_,
        .total_released_bytes = released_bytes_,
        .metadata_bytes = 0,  // not modeled; use free_extent_count() instead
        .peak_metadata_bytes = 0,
        .reserved_bytes = 0,
    };
  }

  [[nodiscard]] std::uint64_t largest_free_extent_bytes() const {
    return by_size_.empty() ? 0 : by_size_.rbegin()->first * block_size_bytes;
  }

  [[nodiscard]] std::size_t free_extent_count() const { return by_start_.size(); }

 private:
  std::optional<std::uint64_t> pick(std::uint64_t n) const {
    switch (policy_) {
      case Policy::first_fit:
        for (const auto& [start, length] : by_start_) {
          if (length >= n) {
            return start;
          }
        }
        return std::nullopt;
      case Policy::best_fit: {
        // (length, start) order: smallest length >= n, then lowest start.
        const auto it = by_size_.lower_bound({n, 0});
        return it == by_size_.end() ? std::nullopt : std::optional(it->second);
      }
      case Policy::good_fit:
      case Policy::good_fit_own_class: {
        // n's own class may hold members shorter than n, so it needs a length check.
        const auto own_class_fit = [&]() -> std::optional<std::uint64_t> {
          const auto own = by_class_.find(class_min(n));
          if (own != by_class_.end()) {
            for (const auto start : own->second) {  // ascending addresses
              if (by_start_.at(start) >= n) {
                return start;
              }
            }
          }
          return std::nullopt;
        };
        if (policy_ == Policy::good_fit_own_class) {
          if (const auto fit = own_class_fit()) {
            return fit;
          }
        }
        // Every member of a class named >= n fits; take the smallest such class.
        const auto guaranteed = by_class_.lower_bound(n);
        if (guaranteed != by_class_.end()) {
          return *guaranteed->second.begin();
        }
        // Only n's own class is left; "full" must still mean nothing fits anywhere.
        return own_class_fit();
      }
      case Policy::next_fit: {
        // Lowest s >= cursor with room; else lowest s < cursor (as in the experiment branch).
        auto it = by_start_.upper_bound(cursor_);
        if (it != by_start_.begin()) {
          const auto& [start, length] = *std::prev(it);  // start <= cursor
          if (start + length >= cursor_ + n) {
            return cursor_;
          }
        }
        for (; it != by_start_.end(); ++it) {
          if (it->second >= n) {
            return it->first;
          }
        }
        for (auto wrap = by_start_.begin(); wrap != by_start_.end() && wrap->first < cursor_;
             ++wrap) {
          if (wrap->second >= n) {
            return wrap->first;
          }
        }
        return std::nullopt;
      }
    }
    return std::nullopt;
  }

  // Removes [start, start + n) from the free extent that contains it.
  void take(std::uint64_t start, std::uint64_t n) {
    const auto it = std::prev(by_start_.upper_bound(start));
    const auto [free_start, free_length] = *it;
    erase_free(it);
    if (start > free_start) {
      insert_free(free_start, start - free_start);
    }
    if (start + n < free_start + free_length) {
      insert_free(start + n, free_start + free_length - start - n);
    }
  }

  bool overlaps_free(std::uint64_t first, std::uint64_t n) const {
    const auto next = by_start_.upper_bound(first);
    if (next != by_start_.end() && next->first < first + n) {
      return true;
    }
    return next != by_start_.begin() && [&] {
      const auto& [start, length] = *std::prev(next);
      return start + length > first;
    }();
  }

  // Adds [first, first + n) and merges it with free neighbors on either side.
  void insert_merged(std::uint64_t first, std::uint64_t n) {
    auto next = by_start_.lower_bound(first);
    if (next != by_start_.end() && next->first == first + n) {
      n += next->second;
      next = erase_free(next);
    }
    if (next != by_start_.begin()) {
      const auto prev = std::prev(next);
      if (prev->first + prev->second == first) {
        first = prev->first;
        n += prev->second;
        erase_free(prev);
      }
    }
    insert_free(first, n);
  }

  // A length's class is named by its smallest member: keep the top
  // (1 + class_sub_bits_) bits, e.g. sub_bits 2 maps 13 = 0b1101 to 12 = 0b1100.
  // Runs of 1024 blocks or more fit any request and share the top class.
  [[nodiscard]] std::uint64_t class_min(std::uint64_t length) const {
    length = std::min<std::uint64_t>(length, max_request_bytes / block_size_bytes);
    const auto width = static_cast<unsigned>(std::bit_width(length));
    const auto dropped = width > class_sub_bits_ + 1 ? width - class_sub_bits_ - 1 : 0;
    return (length >> dropped) << dropped;
  }

  void insert_free(std::uint64_t start, std::uint64_t length) {
    by_start_.emplace(start, length);
    by_size_.emplace(length, start);
    by_class_[class_min(length)].insert(start);
  }

  std::map<std::uint64_t, std::uint64_t>::iterator erase_free(
      std::map<std::uint64_t, std::uint64_t>::iterator it) {
    by_size_.erase({it->second, it->first});
    const auto c = by_class_.find(class_min(it->second));
    c->second.erase(it->first);
    if (c->second.empty()) {
      by_class_.erase(c);  // keep only non-empty classes, so begin() is a hit
    }
    return by_start_.erase(it);
  }

  std::uint64_t blocks_;
  Policy policy_;
  unsigned class_sub_bits_;
  std::uint64_t cursor_ = 0;
  std::map<std::uint64_t, std::uint64_t> by_start_;            // start -> length (blocks)
  std::set<std::pair<std::uint64_t, std::uint64_t>> by_size_;  // (length, start)
  std::map<std::uint64_t, std::set<std::uint64_t>> by_class_;  // class_min -> starts
  std::uint64_t allocations_ = 0;
  std::uint64_t releases_ = 0;
  std::uint64_t allocated_bytes_ = 0;
  std::uint64_t released_bytes_ = 0;
};

}  // namespace disk_space::experiments
