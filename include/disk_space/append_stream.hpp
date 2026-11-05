#pragma once

#include <cstdint>
#include <disk_space/allocator.hpp>
#include <expected>
#include <optional>

namespace disk_space {

// Allocates the pieces of one growing object (e.g. a file written sequentially)
// with preallocation: a reserved window sits ahead of the data and each append
// takes its piece from the window's front, so consecutive appends are contiguous.
// When the window runs out, its leftover is returned and the next window is
// reserved right where the data ends, taking whatever room is free there (up to a
// full window); otherwise by good fit elsewhere, trying a full window and then
// halves of it down to the requested size. An append therefore fails only when no
// free run of its size exists outside other reservations.
//
// window_bytes = 0 disables preallocation (every append is a plain allocate).
// Pieces are ordinary allocations: release each with Allocator::release.
// One stream per writer; a stream is not thread-safe (the allocator is).
class AppendStream final {
 public:
  explicit AppendStream(Allocator& allocator, std::uint64_t window_bytes = max_request_bytes);
  ~AppendStream();  // returns the unused window

  AppendStream(const AppendStream&) = delete;
  AppendStream& operator=(const AppendStream&) = delete;
  AppendStream(AppendStream&&) = delete;
  AppendStream& operator=(AppendStream&&) = delete;

  // Next piece of size_bytes (4 KiB multiple, at most 4 MiB).
  [[nodiscard]] std::expected<Extent, AllocationError> append(std::uint64_t size_bytes);

  // Returns the unused window. Appending afterwards is allowed and tries to
  // continue right after the last piece.
  void close();

  // Space currently held ahead of the data (0 when closed or disabled).
  [[nodiscard]] std::uint64_t reserved_bytes() const;

 private:
  [[nodiscard]] std::expected<Extent, AllocationError> refill(std::uint64_t size_bytes);

  Allocator& allocator_;
  std::uint64_t window_bytes_;
  std::optional<Extent> window_;
  std::optional<std::uint64_t> next_offset_;  // where the data would continue
};

}  // namespace disk_space
