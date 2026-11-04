#pragma once

#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <expected>
#include <memory>
#include <vector>

namespace disk_space {

// The address range split into shard_count equal shards (the last may be
// shorter), each an independent Allocator with its own lock, so threads that
// use different shards never contend. Same operations as Allocator.
//
// Differences from a single Allocator:
// - An extent never crosses a shard boundary.
// - allocate approximates good fit across shards without a global lock: it uses
//   the calling thread's home shard (assigned round-robin on first use) when that
//   shard has a free run of the request's own class, the best class possible;
//   otherwise the shard whose lock-free class mask shows the smallest class that
//   surely fits. Only if no shard shows one does it search every shard under its
//   lock. It reports no_contiguous_space only after every shard failed. Under
//   concurrency the shards are checked one after another, not at one instant.
// - snapshot() sums per-shard snapshots; each is consistent, the sum is exact
//   only when no other thread is changing the allocator.
// - largest_free_extent_bytes() is the largest allocatable extent: the maximum
//   over shards of each shard's largest free run.
class ShardedAllocator final {
 public:
  static constexpr std::size_t default_shard_count = 16;

  // Capacity as for Allocator; 1 <= shard_count <= capacity / 4 KiB.
  // Throws std::invalid_argument or std::bad_alloc.
  explicit ShardedAllocator(std::uint64_t capacity_bytes = default_capacity_bytes,
                            std::size_t shard_count = default_shard_count);
  ~ShardedAllocator();

  ShardedAllocator(const ShardedAllocator&) = delete;
  ShardedAllocator& operator=(const ShardedAllocator&) = delete;
  ShardedAllocator(ShardedAllocator&&) = delete;
  ShardedAllocator& operator=(ShardedAllocator&&) = delete;

  [[nodiscard]] std::expected<Extent, AllocationError> allocate(std::uint64_t size_bytes);
  [[nodiscard]] std::expected<void, ReleaseError> release(Extent extent);
  [[nodiscard]] Snapshot snapshot() const;
  [[nodiscard]] std::uint64_t largest_free_extent_bytes() const;

  [[nodiscard]] std::size_t shard_count() const { return shards_.size(); }
  // Size of every shard but possibly the last; shard i starts at i * shard_bytes().
  [[nodiscard]] std::uint64_t shard_bytes() const { return shard_bytes_; }

 private:
  std::uint64_t capacity_bytes_;
  std::uint64_t shard_bytes_;
  std::vector<std::unique_ptr<Allocator>> shards_;
};

}  // namespace disk_space
