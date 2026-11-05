#include <algorithm>
#include <cstdint>
#include <disk_space/append_stream.hpp>

namespace disk_space {

AppendStream::AppendStream(Allocator& allocator, std::uint64_t window_bytes)
    : allocator_(allocator), window_bytes_(std::min(window_bytes, max_request_bytes)) {}

AppendStream::~AppendStream() { close(); }

std::expected<Extent, AllocationError> AppendStream::append(std::uint64_t size_bytes) {
  if (window_bytes_ == 0) {
    return allocator_.allocate(size_bytes);  // preallocation disabled
  }
  if (size_bytes == 0 || size_bytes % block_size_bytes != 0 || size_bytes > max_request_bytes) {
    return std::unexpected(AllocationError::invalid_size);
  }
  if (!window_ || window_->size_bytes < size_bytes) {
    if (const auto refilled = refill(size_bytes); !refilled) {
      return refilled;
    }
  }
  const auto piece = allocator_.allocate_from(*window_, size_bytes);
  if (piece) {
    next_offset_ = piece->offset_bytes + piece->size_bytes;
  }
  return piece;
}

std::expected<Extent, AllocationError> AppendStream::refill(std::uint64_t size_bytes) {
  // Return the leftover first: it starts exactly where the data continues, so the
  // new window can be reserved over it and stay contiguous with the last piece.
  close();
  const auto want = std::max(window_bytes_, size_bytes);
  std::expected<Extent, AllocationError> window =
      std::unexpected(AllocationError::no_contiguous_space);
  if (next_offset_) {
    window = allocator_.reserve_at(*next_offset_, want);  // continue in place
  }
  if (!window) {
    window = allocator_.reserve(want);  // elsewhere, by good fit
  }
  if (!window && want > size_bytes) {
    window = allocator_.reserve(size_bytes);  // just this piece
  }
  if (!window) {
    return window;
  }
  window_ = *window;
  return *window;
}

void AppendStream::close() {
  if (window_ && window_->size_bytes > 0) {
    // Cannot fail: the window is space this stream reserved and still holds.
    (void)allocator_.release_reservation(*window_);
  }
  window_.reset();
}

std::uint64_t AppendStream::reserved_bytes() const { return window_ ? window_->size_bytes : 0; }

}  // namespace disk_space
