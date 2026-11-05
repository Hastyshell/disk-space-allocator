#include <cstddef>
#include <cstdint>
#include <disk_space/allocator.hpp>
#include <disk_space/append_stream.hpp>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using disk_space::AllocationError;
using disk_space::Allocator;
using disk_space::AppendStream;
using disk_space::Extent;

constexpr std::uint64_t kib = 1024;
constexpr std::uint64_t mib = 1024 * kib;

void require(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Number of contiguous runs the pieces form, in append order.
std::size_t fragments(const std::vector<Extent>& pieces) {
  std::size_t runs = 0;
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    if (i == 0 || pieces[i].offset_bytes != pieces[i - 1].offset_bytes + pieces[i - 1].size_bytes) {
      ++runs;
    }
  }
  return runs;
}

Extent append_ok(AppendStream& stream, std::uint64_t size, const std::string& what) {
  const auto piece = stream.append(size);
  require(piece.has_value(), what + ": append failed");
  return *piece;
}

void appends_stay_contiguous_across_windows() {
  Allocator allocator(16 * mib);
  AppendStream stream(allocator, 64 * kib);
  std::vector<Extent> pieces;
  for (int i = 0; i < 10; ++i) {  // 160 KiB: crosses two window refills
    pieces.push_back(append_ok(stream, 16 * kib, "append " + std::to_string(i)));
  }
  require(fragments(pieces) == 1, "pieces should form one contiguous run");
  const auto s = allocator.snapshot();
  require(s.used_bytes == 160 * kib && s.successful_allocations == 10, "accounting wrong");
  require(s.reserved_bytes == stream.reserved_bytes() && stream.reserved_bytes() == 32 * kib,
          "the window ahead should hold 32 KiB");
}

// Without preallocation, two interleaved writers alternate pieces; with windows
// each keeps its own contiguous run.
void interleaved_streams_keep_their_own_runs() {
  for (const std::uint64_t window : {std::uint64_t{0}, 1 * mib}) {
    Allocator allocator(16 * mib);
    AppendStream a(allocator, window);
    AppendStream b(allocator, window);
    std::vector<Extent> a_pieces;
    std::vector<Extent> b_pieces;
    for (int i = 0; i < 16; ++i) {
      a_pieces.push_back(append_ok(a, 16 * kib, "a"));
      b_pieces.push_back(append_ok(b, 16 * kib, "b"));
    }
    if (window == 0) {
      require(fragments(a_pieces) == 16 && fragments(b_pieces) == 16,
              "without windows, interleaved pieces should alternate");
    } else {
      require(fragments(a_pieces) == 1 && fragments(b_pieces) == 1,
              "with windows, each stream should stay contiguous");
    }
  }
}

// When the space after a window is taken, the next window goes elsewhere.
void blocked_window_moves_elsewhere() {
  Allocator allocator(16 * mib);
  AppendStream stream(allocator, 64 * kib);
  std::vector<Extent> pieces;
  for (int i = 0; i < 4; ++i) {
    pieces.push_back(append_ok(stream, 16 * kib, "fill window"));
  }
  require(stream.reserved_bytes() == 0, "window should be exactly used up");
  const auto blocker = allocator.allocate(4 * kib);  // takes the block right after
  require(blocker && blocker->offset_bytes == pieces.back().offset_bytes + 16 * kib,
          "setup: blocker should sit right after the stream");
  pieces.push_back(append_ok(stream, 16 * kib, "after blocker"));
  require(fragments(pieces) == 2, "the stream should continue in a second run");
}

// Good fit alone would move the stream: an exact 64 KiB hole lies further away,
// while the space right after the stream is free but in a larger class. Refilling
// in place keeps the stream in one run. The 24 KiB appends also leave a 16 KiB
// leftover that must be returned before the new window can cover it.
void window_continues_in_place() {
  Allocator allocator(16 * mib);
  AppendStream stream(allocator, 64 * kib);
  std::vector<Extent> pieces;
  pieces.push_back(append_ok(stream, 24 * kib, "first"));   // window [0, 64K)
  pieces.push_back(append_ok(stream, 24 * kib, "second"));  // leftover [48K, 64K)
  const auto p = allocator.allocate(1 * mib);               // [64K, 64K + 1M)
  const auto spacer1 = allocator.allocate(4 * kib);
  const auto x = allocator.allocate(64 * kib);  // future exact hole
  const auto spacer2 = allocator.allocate(4 * kib);
  require(p && spacer1 && x && spacer2 && p->offset_bytes == 64 * kib, "setup");
  require(allocator.release(*x).has_value() && allocator.release(*p).has_value(), "setup");
  pieces.push_back(append_ok(stream, 24 * kib, "third"));  // needs a new window
  require(fragments(pieces) == 1, "the stream should continue in place");
  require(allocator.snapshot().reserved_bytes == stream.reserved_bytes(),
          "the old leftover must not stay reserved");
}

// window_bytes = 0 must place exactly like Allocator::allocate. The layout from
// the in-place case separates them: plain good fit takes an exact 24 KiB hole away
// from the stream rather than continuing in place.
void zero_window_is_plain_allocation() {
  Allocator via_stream(16 * mib);
  Allocator direct(16 * mib);
  AppendStream stream(via_stream, 0);
  std::vector<std::uint64_t> a;
  std::vector<std::uint64_t> b;
  const auto both = [&](std::uint64_t size) {
    a.push_back(append_ok(stream, size, "stream").offset_bytes);
    b.push_back(direct.allocate(size)->offset_bytes);
  };
  both(24 * kib);
  both(24 * kib);
  for (auto* allocator : {&via_stream, &direct}) {
    const auto p = allocator->allocate(1 * mib);
    const auto spacer1 = allocator->allocate(4 * kib);
    const auto x = allocator->allocate(24 * kib);
    const auto spacer2 = allocator->allocate(4 * kib);
    require(p && spacer1 && x && spacer2, "setup");
    require(allocator->release(*x).has_value() && allocator->release(*p).has_value(), "setup");
  }
  both(24 * kib);
  require(a == b, "a zero window should place exactly like allocate");
}

void close_returns_the_window() {
  Allocator allocator(16 * mib);
  {
    AppendStream stream(allocator, 1 * mib);
    (void)append_ok(stream, 4 * kib, "first");
    require(allocator.snapshot().reserved_bytes == 1 * mib - 4 * kib, "window not reserved");
    stream.close();
    require(allocator.snapshot().reserved_bytes == 0, "close kept the window");
    const auto again = append_ok(stream, 4 * kib, "after close");
    require(again.offset_bytes == 4 * kib, "append after close should continue after the data");
  }  // destructor returns the new window
  const auto s = allocator.snapshot();
  require(s.reserved_bytes == 0, "destructor kept the window");
  require(s.used_bytes == 8 * kib, "pieces must survive the stream");
  require(allocator.largest_free_extent_bytes() == 16 * mib - 8 * kib, "space not returned");
}

// The window falls back to the exact request when nothing larger fits, so an
// append fails only when its own size does not fit.
void append_fails_only_when_its_size_does_not_fit() {
  Allocator allocator(64 * kib);
  const auto big = allocator.allocate(56 * kib);
  require(big.has_value(), "setup");
  AppendStream stream(allocator, 32 * kib);
  const auto piece = append_ok(stream, 8 * kib, "last 8 KiB");
  require(piece.offset_bytes == 56 * kib, "should take the only free 8 KiB");
  const auto none = stream.append(4 * kib);
  require(!none && none.error() == AllocationError::no_contiguous_space, "full should fail");
  require(!stream.append(0) && stream.append(0).error() == AllocationError::invalid_size,
          "zero size should be invalid");
}

// A request that is not a power of two must still try its exact size: here only
// 12 KiB is free and halving a 32 KiB window goes 32, 16, 8.
void exact_size_is_tried_after_halving() {
  Allocator allocator(64 * kib);
  const auto big = allocator.allocate(52 * kib);
  require(big.has_value(), "setup");
  AppendStream stream(allocator, 32 * kib);
  const auto piece = stream.append(12 * kib);
  require(piece && piece->offset_bytes == 52 * kib, "12 KiB fits exactly and must be found");
}

// With no room for a full window, the window halves rather than shrinking straight
// to the request: only 16 KiB is free and the window is 32 KiB, so the stream
// should hold a 16 KiB window (12 KiB left after a 4 KiB piece), not just 4 KiB.
void window_halves_when_space_is_short() {
  Allocator allocator(64 * kib);
  const auto big = allocator.allocate(48 * kib);
  require(big.has_value(), "setup");
  AppendStream stream(allocator, 32 * kib);
  const auto piece = stream.append(4 * kib);
  require(piece && piece->offset_bytes == 48 * kib, "should use the free 16 KiB");
  require(stream.reserved_bytes() == 12 * kib, "the window should have halved to 16 KiB");
}

void pieces_release_individually() {
  Allocator allocator(16 * mib);
  AppendStream stream(allocator, 1 * mib);
  std::vector<Extent> pieces;
  for (int i = 0; i < 8; ++i) {
    pieces.push_back(append_ok(stream, 8 * kib, "append"));
  }
  stream.close();
  for (const auto& piece : pieces) {
    require(allocator.release(piece).has_value(), "piece release failed");
  }
  const auto s = allocator.snapshot();
  require(s.used_bytes == 0 && s.reserved_bytes == 0 && s.live_allocations == 0,
          "everything should be free");
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> cases{
      {"appends stay contiguous across windows", appends_stay_contiguous_across_windows},
      {"interleaved streams keep their own runs", interleaved_streams_keep_their_own_runs},
      {"blocked window moves elsewhere", blocked_window_moves_elsewhere},
      {"window continues in place", window_continues_in_place},
      {"zero window is plain allocation", zero_window_is_plain_allocation},
      {"close returns the window", close_returns_the_window},
      {"append fails only when its size does not fit",
       append_fails_only_when_its_size_does_not_fit},
      {"exact size is tried after halving", exact_size_is_tried_after_halving},
      {"window halves when space is short", window_halves_when_space_is_short},
      {"pieces release individually", pieces_release_individually},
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
