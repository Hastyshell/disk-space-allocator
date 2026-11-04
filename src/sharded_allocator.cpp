#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <disk_space/sharded_allocator.hpp>
#include <memory>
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
  const auto home = thread_home_index() % shards_.size();
  for (std::size_t i = 0; i < shards_.size(); ++i) {
    const auto shard = (home + i) % shards_.size();
    const auto result = shards_[shard]->allocate(size_bytes);
    if (result) {
      return Extent{shard * shard_bytes_ + result->offset_bytes, result->size_bytes};
    }
    if (result.error() == AllocationError::invalid_size) {
      return result;  // the same for every shard
    }
  }
  return std::unexpected(AllocationError::no_contiguous_space);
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
