#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>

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
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace disk_space
