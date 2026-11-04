#pragma once

#include <cstdint>
#include <disk_space/allocator.hpp>
#include <optional>
#include <utility>
#include <vector>

#include "allocator_impl.hpp"

namespace disk_space {

// Test-only access to the private layout. Production code never uses it.
struct AllocatorTestAccess {
  static const auto& l0(const Allocator& allocator) { return allocator.impl_->l0; }
  static const auto& l1(const Allocator& allocator) { return allocator.impl_->l1; }
  static const auto& l2(const Allocator& allocator) { return allocator.impl_->l2; }

  // Replaces every L0 word, then rebuilds L1/L2 exactly as construction does.
  static void set_l0(Allocator& allocator, std::vector<std::uint64_t> words) {
    allocator.impl_->l0 = std::move(words);
    allocator.impl_->rebuild_summaries();
  }

  static std::size_t size_class(std::uint64_t length) {
    return Allocator::Impl::size_class(length);
  }
  static std::uint64_t class_min(std::size_t size_class) {
    return Allocator::Impl::class_min(size_class);
  }
  static auto group_classes(const Allocator& allocator, std::size_t group) {
    return allocator.impl_->group_classes(group);
  }
  static std::size_t group_count(const Allocator& allocator) {
    return allocator.impl_->group_count;
  }
  static bool group_has_class(const Allocator& allocator, std::size_t size_class,
                              std::size_t group) {
    const auto& impl = *allocator.impl_;
    return (impl.class_groups[size_class * impl.class_words + group / 64] >> (group % 64)) & 1;
  }
  static bool summary_bit(const Allocator& allocator, std::size_t size_class,
                          std::size_t word_index) {
    const auto& impl = *allocator.impl_;
    return (impl.class_summary[size_class * impl.summary_words + word_index / 64] >>
            (word_index % 64)) &
           1;
  }
  static std::uint64_t class_word(const Allocator& allocator, std::size_t size_class,
                                  std::size_t word_index) {
    const auto& impl = *allocator.impl_;
    return impl.class_groups[size_class * impl.class_words + word_index];
  }
  static std::size_t class_words(const Allocator& allocator) {
    return allocator.impl_->class_words;
  }
  static std::uint64_t class_group_count(const Allocator& allocator, std::size_t size_class) {
    return allocator.impl_->class_group_count[size_class];
  }
  static std::optional<std::size_t> next_group_with_class(const Allocator& allocator,
                                                          std::size_t size_class,
                                                          std::size_t from_group) {
    return allocator.impl_->next_group_with_class(size_class, from_group);
  }

  static std::optional<std::uint64_t> find_good_fit(const Allocator& allocator,
                                                    std::uint64_t needed_blocks) {
    return allocator.impl_->find_good_fit(needed_blocks);
  }

  static std::optional<std::uint64_t> find_first_fit(const Allocator& allocator,
                                                     std::uint64_t needed_blocks) {
    return allocator.impl_->find_first_fit(needed_blocks);
  }
};

}  // namespace disk_space
