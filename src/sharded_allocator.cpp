#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <disk_space/sharded_allocator.hpp>
#include <memory>
#include <optional>
#include <stdexcept>

namespace disk_space {
namespace {

// Each thread gets a home index on first use, round-robin, so up to N threads
// start on N different shards. The index is shared by all ShardedAllocators.
std::size_t thread_home_index() {
  static std::atomic<std::size_t> next{0};
  thread_local const std::size_t home = next.fetch_add(1, std::memory_order_relaxed);
  return home;
}

// Validates at the boundary; returns the size of every shard but possibly the last.
std::uint64_t checked_shard_bytes(std::uint64_t capacity_bytes, std::size_t shard_count) {
  if (capacity_bytes == 0 || capacity_bytes > default_capacity_bytes ||
      capacity_bytes % block_size_bytes != 0) {
    throw std::invalid_argument("capacity must be a positive 4 KiB multiple, at most 1 TiB");
  }
  const auto blocks = capacity_bytes / block_size_bytes;
  if (shard_count == 0 || shard_count > blocks) {
    throw std::invalid_argument("shard count must be between 1 and the number of blocks");
  }
  const auto shard_blocks = (blocks + shard_count - 1) / shard_count;  // round up
  // Rounding up can leave fewer non-empty shards than requested (e.g. 10 blocks
  // in 4 shards of 3 leaves the 4th with 1); every shard must hold a block.
  if ((shard_count - 1) * shard_blocks >= blocks) {
    throw std::invalid_argument("shard count leaves an empty shard for this capacity");
  }
  return shard_blocks * block_size_bytes;
}

}  // namespace

ShardedAllocator::ShardedAllocator(std::uint64_t capacity_bytes, std::size_t shard_count)
    : capacity_bytes_(capacity_bytes),
      shard_bytes_(checked_shard_bytes(capacity_bytes, shard_count)) {
  shards_.reserve(shard_count);
  for (std::size_t i = 0; i < shard_count; ++i) {
    const auto first = i * shard_bytes_;
    shards_.push_back(std::make_unique<Allocator>(std::min(shard_bytes_, capacity_bytes_ - first)));
  }
}

ShardedAllocator::~ShardedAllocator() = default;

std::expected<Extent, AllocationError> ShardedAllocator::allocate(std::uint64_t size_bytes) {
  if (size_bytes == 0 || size_bytes % block_size_bytes != 0 || size_bytes > max_request_bytes) {
    return std::unexpected(AllocationError::invalid_size);
  }
  const auto count = shards_.size();
  const auto home = thread_home_index() % count;
  const auto global = [&](std::size_t shard, Extent local) {
    return Extent{shard * shard_bytes_ + local.offset_bytes, local.size_bytes};
  };

  // 1. A run of the request's own class is the best any shard can offer, so if
  //    the home shard has one, nothing is lost by not looking elsewhere. This is
  //    the common, contention-free path.
  const auto own = Allocator::request_class(size_bytes);
  if (const auto local = shards_[home]->allocate_if_class_at_most(size_bytes, own)) {
    return global(home, *local);
  }
  // 1b. Other shards may hold an own-class run that fits. Their masks show which
  //     have own-class runs at all; check a few of those, skipping any shard whose
  //     lock is busy (usually another thread's home) instead of waiting for it.
  constexpr std::size_t own_class_probes = 2;
  for (std::size_t i = 1, probes = 0; i < count && probes < own_class_probes; ++i) {
    const auto shard = (home + i) % count;
    if (shards_[shard]->published_class_at_least(own) != std::optional<std::size_t>(own)) {
      continue;
    }
    ++probes;
    if (const auto local = shards_[shard]->try_allocate_if_class_at_most(size_bytes, own)) {
      return global(shard, *local);
    }
  }
  // 2. Otherwise pick the shard with the smallest class that surely fits, from each
  //    shard's lock-free class mask, and lock only that shard. The commit re-checks
  //    under its lock, so a stale mask costs a retry, never a wrong extent.
  const auto guaranteed = Allocator::guaranteed_class(size_bytes);
  for (std::size_t attempt = 0; attempt < count; ++attempt) {
    std::optional<std::size_t> best_shard;
    std::size_t best_class = 0;
    for (std::size_t i = 0; i < count; ++i) {
      const auto shard = (home + i) % count;
      const auto c = shards_[shard]->published_class_at_least(guaranteed);
      if (c && (!best_shard || *c < best_class)) {
        best_shard = shard;
        best_class = *c;
      }
    }
    if (!best_shard) {
      break;  // no shard has a run that surely fits; only the locked search can tell
    }
    if (const auto local =
            shards_[*best_shard]->allocate_if_class_at_most(size_bytes, best_class)) {
      return global(*best_shard, *local);
    }
  }
  // 3. Rare: only own-class runs (which may be too short) could fit, or races kept
  //    beating step 2. Query every shard under its lock: good fit across shards.
  //    Each retry follows a change by another thread.
  for (;;) {
    std::optional<std::size_t> best_shard;
    std::size_t best_class = 0;
    for (std::size_t i = 0; i < count; ++i) {
      const auto shard = (home + i) % count;
      const auto c = shards_[shard]->good_fit_class(size_bytes);
      if (c && (!best_shard || *c < best_class)) {
        best_shard = shard;
        best_class = *c;
      }
    }
    if (!best_shard) {
      return std::unexpected(AllocationError::no_contiguous_space);
    }
    if (const auto local =
            shards_[*best_shard]->allocate_if_class_at_most(size_bytes, best_class)) {
      return global(*best_shard, *local);
    }
  }
}

std::expected<void, ReleaseError> ShardedAllocator::release(Extent extent) {
  if (extent.offset_bytes >= capacity_bytes_) {
    return std::unexpected(ReleaseError::invalid_extent);
  }
  const auto shard = extent.offset_bytes / shard_bytes_;
  const auto local = extent.offset_bytes - shard * shard_bytes_;
  // The shard checks size, alignment, and its own bounds, so an extent that
  // runs past this shard's end is rejected there (no offset + size overflow).
  return shards_[shard]->release({local, extent.size_bytes});
}

Snapshot ShardedAllocator::snapshot() const {
  Snapshot total{};
  for (const auto& shard : shards_) {
    const auto s = shard->snapshot();
    total.capacity_bytes += s.capacity_bytes;
    total.used_bytes += s.used_bytes;
    total.live_allocations += s.live_allocations;
    total.successful_allocations += s.successful_allocations;
    total.successful_releases += s.successful_releases;
    total.total_allocated_bytes += s.total_allocated_bytes;
    total.total_released_bytes += s.total_released_bytes;
    total.metadata_bytes += s.metadata_bytes;
    total.peak_metadata_bytes += s.peak_metadata_bytes;
    total.reserved_bytes += s.reserved_bytes;
  }
  const auto own = sizeof(ShardedAllocator) + shards_.capacity() * sizeof(shards_[0]);
  total.metadata_bytes += own;
  total.peak_metadata_bytes += own;
  return total;
}

std::uint64_t ShardedAllocator::largest_free_extent_bytes() const {
  std::uint64_t largest = 0;
  for (const auto& shard : shards_) {
    largest = std::max(largest, shard->largest_free_extent_bytes());
  }
  return largest;
}

}  // namespace disk_space
