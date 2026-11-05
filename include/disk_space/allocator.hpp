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
  invalid_reservation,  // allocate_from: the window is not reserved space or too small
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
  // Reserved by reserve()/reserve_at() and not yet handed out: neither free nor
  // used. capacity = used + reserved + free.
  std::uint64_t reserved_bytes;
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

  // ---- Preallocation ----
  // A reservation holds a contiguous window that nobody else can allocate, without
  // counting it as used. Pieces are then handed out from its front with
  // allocate_from; each piece is an ordinary allocation (release it with release).
  // The caller owns the window and must return what is left with
  // release_reservation. Same size rules as allocate.

  // Reserves a window by good fit.
  [[nodiscard]] std::expected<Extent, AllocationError> reserve(std::uint64_t size_bytes);
  // Reserves exactly [offset, offset + size) if all of it is free; otherwise
  // no_contiguous_space (invalid_size for bad geometry). Used to extend a window
  // right where the previous one ended.
  [[nodiscard]] std::expected<Extent, AllocationError> reserve_at(std::uint64_t offset_bytes,
                                                                  std::uint64_t size_bytes);
  // Reserves the free run starting exactly at offset, up to max_bytes long, if it
  // is at least min_bytes long; otherwise no_contiguous_space. Grows a window in
  // place by whatever room there is.
  [[nodiscard]] std::expected<Extent, AllocationError> reserve_up_to(std::uint64_t offset_bytes,
                                                                     std::uint64_t min_bytes,
                                                                     std::uint64_t max_bytes);
  // Takes size_bytes from the front of `window` as an allocation and shrinks the
  // window. invalid_reservation if the window does not cover it with reserved space.
  [[nodiscard]] std::expected<Extent, AllocationError> allocate_from(Extent& window,
                                                                     std::uint64_t size_bytes);
  // Returns a window's remaining reserved space to the free pool.
  [[nodiscard]] std::expected<void, ReleaseError> release_reservation(Extent window);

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
