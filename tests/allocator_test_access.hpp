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

  static std::optional<std::uint64_t> find_first_fit(const Allocator& allocator,
                                                     std::uint64_t needed_blocks) {
    return allocator.impl_->find_first_fit(needed_blocks);
  }
};

}  // namespace disk_space
