#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

namespace disk_space {

inline constexpr std::uint64_t block_size_bytes = 4ULL * 1024;
inline constexpr std::uint64_t max_request_bytes = 4ULL * 1024 * 1024;
inline constexpr std::uint64_t default_capacity_bytes = 1ULL << 40;

// A half-open byte range [offset_bytes, offset_bytes + size_bytes).
// Both values are multiples of block_size_bytes; offset zero is valid.
struct Extent {
  std::uint64_t offset_bytes;
  std::uint64_t size_bytes;
};

enum class AllocationError {
  invalid_size,
  no_contiguous_space,
};

enum class ReleaseError {
  invalid_extent,
};

// One consistent observation of allocator-owned state. No benchmark/RSS data.
struct Snapshot {
  std::uint64_t capacity_bytes;
  std::uint64_t used_bytes;
  std::uint64_t live_allocations;
  std::uint64_t successful_allocations;
  std::uint64_t successful_releases;
  std::uint64_t total_allocated_bytes;
  std::uint64_t total_released_bytes;
  std::size_t metadata_bytes;
  std::size_t peak_metadata_bytes;
};

// Manages addresses only; performs no disk I/O and provides no persistence.
// Public operations may be called concurrently after construction.
class Allocator final {
 public:
  // Starts entirely free. Capacity must be a positive multiple of 4 KiB,
  // no greater than 1 TiB. Throws std::invalid_argument or std::bad_alloc.
  explicit Allocator(std::uint64_t capacity_bytes = default_capacity_bytes);
  ~Allocator();

  Allocator(const Allocator&) = delete;
  Allocator& operator=(const Allocator&) = delete;
  Allocator(Allocator&&) = delete;
  Allocator& operator=(Allocator&&) = delete;

  // Returns exactly the requested length as one contiguous extent.
  // Zero, unaligned sizes, and sizes above 4 MiB are invalid_size.
  // Failure leaves live extents, usage, and successful-operation counters unchanged.
  [[nodiscard]] std::expected<Extent, AllocationError> allocate(std::uint64_t size_bytes);

  // Caller must return a complete live extent from this allocator exactly once.
  // Rejects invalid geometry or any already-free block without changing state.
  // Does not promise detection of forged subranges or stale extents after reuse.
  [[nodiscard]] std::expected<void, ReleaseError> release(Extent extent);

  // Constant-size accounting under synchronization; does not scan free space.
  [[nodiscard]] Snapshot snapshot() const;

  // Exact diagnostic, potentially a full scan. Avoid in the timed hot path.
  [[nodiscard]] std::uint64_t largest_free_extent_bytes() const;

 private:
  friend struct AllocatorTestAccess;
  friend class ShardedAllocator;

  // Hooks for ShardedAllocator to compare shards by size class. size_bytes must
  // already be valid. The size class of a request of size_bytes, and of the free
  // run good fit would choose here (none if nothing fits):
  [[nodiscard]] static std::size_t request_class(std::uint64_t size_bytes);
  [[nodiscard]] std::optional<std::size_t> good_fit_class(std::uint64_t size_bytes) const;
  // The smallest class all of whose runs fit size_bytes (may be 112: none).
  [[nodiscard]] static std::size_t guaranteed_class(std::uint64_t size_bytes);
  // Lock-free hint: the smallest class >= from that currently has a free run here.
  [[nodiscard]] std::optional<std::size_t> published_class_at_least(std::size_t from) const;
  // Allocates as allocate() does, but only if good fit's run has a class <=
  // max_class; otherwise changes nothing and returns none.
  [[nodiscard]] std::optional<Extent> allocate_if_class_at_most(std::uint64_t size_bytes,
                                                                std::size_t max_class);
  // As allocate_if_class_at_most, but returns none at once if another thread holds
  // this allocator's lock, so a caller can try elsewhere instead of waiting.
  [[nodiscard]] std::optional<Extent> try_allocate_if_class_at_most(std::uint64_t size_bytes,
                                                                    std::size_t max_class);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace disk_space
