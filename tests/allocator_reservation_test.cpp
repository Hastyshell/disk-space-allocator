#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator_test_access.hpp"

namespace {

using disk_space::AllocationError;
using disk_space::Allocator;
using disk_space::block_size_bytes;
using disk_space::Extent;
using Access = disk_space::AllocatorTestAccess;

constexpr std::uint64_t kib = 1024;
constexpr std::uint64_t mib = 1024 * kib;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// L1/L2 and the class index must match a rebuild from L0 after any operation.
void require_summaries_consistent(const Allocator& allocator, std::uint64_t capacity,
                                  const std::string& what) {
  Allocator rebuilt(capacity);
  Access::set_l0(rebuilt, Access::l0(allocator));
  require(Access::l1(rebuilt) == Access::l1(allocator), what + ": stale L1");
  require(Access::l2(rebuilt) == Access::l2(allocator), what + ": stale L2");
  for (std::size_t g = 0; g < Access::group_count(allocator); ++g) {
    for (std::size_t c = 0; c < 112; ++c) {
      require(
          Access::group_has_class(allocator, c, g) == Access::group_classes(allocator, g).test(c),
          what + ": stale class index");
    }
  }
}

void reservation_is_not_usage() {
  Allocator allocator(16 * mib);
  const auto window = allocator.reserve(1 * mib);
  require(window.has_value() && window->size_bytes == 1 * mib, "reserve failed");
  const auto s = allocator.snapshot();
  require(s.used_bytes == 0 && s.reserved_bytes == 1 * mib, "reserved space counted as used");
  require(s.successful_allocations == 0, "a reservation is not an allocation");
  require(allocator.largest_free_extent_bytes() == 15 * mib, "reserved space still free");
  require_summaries_consistent(allocator, 16 * mib, "after reserve");
}

void pieces_come_from_the_front() {
  Allocator allocator(16 * mib);
  auto window = *allocator.reserve(1 * mib);
  const auto start = window.offset_bytes;
  const auto a = allocator.allocate_from(window, 8 * kib);
  const auto b = allocator.allocate_from(window, 4 * kib);
  require(a && b, "allocate_from failed");
  require(a->offset_bytes == start && a->size_bytes == 8 * kib, "first piece not at the front");
  require(b->offset_bytes == start + 8 * kib, "second piece not right after the first");
  require(window.offset_bytes == start + 12 * kib && window.size_bytes == 1 * mib - 12 * kib,
          "window not shrunk from the front");
  const auto s = allocator.snapshot();
  require(s.used_bytes == 12 * kib && s.reserved_bytes == 1 * mib - 12 * kib, "accounting wrong");
  require(s.successful_allocations == 2 && s.total_allocated_bytes == 12 * kib, "counts wrong");

  // Pieces are ordinary allocations: each releases on its own.
  require(allocator.release(*a).has_value(), "piece release failed");
  require(allocator.snapshot().live_allocations == 1, "live count wrong after piece release");

  require(allocator.release_reservation(window).has_value(), "release_reservation failed");
  const auto end = allocator.snapshot();
  require(end.reserved_bytes == 0 && end.used_bytes == 4 * kib, "remainder not returned");
  require(allocator.largest_free_extent_bytes() == 16 * mib - (start + 12 * kib) && start == 0,
          "free space after the piece not one run");
  require_summaries_consistent(allocator, 16 * mib, "after pieces");
}

void reserve_at_places_exactly() {
  Allocator allocator(16 * mib);
  const auto used = *allocator.allocate(64 * kib);  // [0, 64 KiB)
  const auto here = allocator.reserve_at(64 * kib, 1 * mib);
  require(here && here->offset_bytes == 64 * kib, "reserve_at on free space failed");
  require(!allocator.reserve_at(32 * kib, 64 * kib), "reserve_at accepted used blocks");
  require(allocator.reserve_at(32 * kib, 64 * kib).error() == AllocationError::no_contiguous_space,
          "overlap should report no_contiguous_space");
  require(!allocator.reserve_at(16 * mib - 4 * kib, 8 * kib), "reserve_at past capacity accepted");
  require(!allocator.reserve_at(1, 4 * kib), "unaligned reserve_at accepted");
  const auto s = allocator.snapshot();
  require(s.reserved_bytes == 1 * mib && s.used_bytes == used.size_bytes,
          "failed reserve_at changed accounting");
  require_summaries_consistent(allocator, 16 * mib, "after reserve_at");
}

void reserve_up_to_takes_what_is_free() {
  Allocator allocator(16 * mib);
  const auto a = *allocator.allocate(64 * kib);        // [0, 64K)
  const auto b = *allocator.allocate(40 * kib);        // [64K, 104K)
  const auto c = *allocator.allocate(4 * kib);         // [104K, 108K) stays used
  require(allocator.release(b).has_value(), "setup");  // 40 KiB free at 64K
  const auto partial = allocator.reserve_up_to(64 * kib, 16 * kib, 1 * mib);
  require(partial && partial->offset_bytes == 64 * kib && partial->size_bytes == 40 * kib,
          "reserve_up_to should take the 40 KiB that are free");
  require(allocator.snapshot().reserved_bytes == 40 * kib, "reserved bytes wrong");
  require(allocator.release_reservation(*partial).has_value(), "release");
  const auto too_small = allocator.reserve_up_to(64 * kib, 48 * kib, 1 * mib);
  require(!too_small && too_small.error() == AllocationError::no_contiguous_space,
          "a free run shorter than the minimum should fail");
  const auto capped = allocator.reserve_up_to(64 * kib, 4 * kib, 8 * kib);
  require(capped && capped->size_bytes == 8 * kib, "the maximum should cap the reservation");
  require(!allocator.reserve_up_to(0, 4 * kib, 8 * kib), "used start accepted");
  require(!allocator.reserve_up_to(16 * mib, 4 * kib, 8 * kib), "start at capacity accepted");
  require(!allocator.reserve_up_to(64 * kib, 8 * kib, 4 * kib), "min above max accepted");
  (void)a;
  (void)c;
  require_summaries_consistent(allocator, 16 * mib, "after reserve_up_to");
}

void misuse_changes_nothing() {
  Allocator allocator(16 * mib);
  auto window = *allocator.reserve(64 * kib);
  const auto data = *allocator.allocate(64 * kib);
  const auto before = allocator.snapshot();

  // Pieces larger than the window, empty, or unaligned.
  require(!allocator.allocate_from(window, 128 * kib), "piece larger than window accepted");
  require(!allocator.allocate_from(window, 0), "empty piece accepted");
  require(!allocator.allocate_from(window, 5 * kib), "unaligned piece accepted");
  // A "window" that is free space is not a reservation.
  Extent free_space{8 * mib, 64 * kib};
  require(!allocator.allocate_from(free_space, 4 * kib), "piece from free space accepted");
  require(!allocator.release_reservation(free_space), "free space released as a reservation");
  // More than is reserved in total cannot be a reservation: [window, data) is all
  // used (64 KiB reserved + 64 KiB data), so only the reserved-total check rejects it.
  require(data.offset_bytes == window.offset_bytes + 64 * kib, "setup: data follows window");
  require(!allocator.release_reservation({window.offset_bytes, 128 * kib}),
          "release_reservation larger than all reservations accepted");
  require(!allocator.reserve(0) && !allocator.reserve(5 * mib), "bad reservation size accepted");

  const auto after = allocator.snapshot();
  require(after.used_bytes == before.used_bytes && after.reserved_bytes == before.reserved_bytes &&
              after.successful_allocations == before.successful_allocations,
          "misuse changed accounting");
  require(window.size_bytes == 64 * kib, "failed allocate_from changed the window");
}

void full_allocator_refuses_reservations() {
  Allocator allocator(64 * kib);
  require(allocator.reserve(64 * kib).has_value(), "reserve all failed");
  const auto again = allocator.reserve(4 * kib);
  require(!again && again.error() == AllocationError::no_contiguous_space,
          "reserve on a full allocator should report no_contiguous_space");
  require(!allocator.allocate(4 * kib), "allocate should fail while all space is reserved");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"reservation is not usage", reservation_is_not_usage},
      {"pieces come from the front", pieces_come_from_the_front},
      {"reserve_at places exactly", reserve_at_places_exactly},
      {"reserve_up_to takes what is free", reserve_up_to_takes_what_is_free},
      {"misuse changes nothing", misuse_changes_nothing},
      {"full allocator refuses reservations", full_allocator_refuses_reservations},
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
