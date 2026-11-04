# Disk-space allocator

C++23 learning project for the JuiceData contiguous disk-space allocation
exercise. This checkpoint implements allocator construction, hierarchical
bitmap initialization, destruction, consistent accounting snapshots,
first-fit allocation, release, the exact largest-free-extent diagnostic, and
the workload core (`tools/workload.hpp`: random writes and deletes until the
first failed allocation). The runner command line, named scenarios, and
concurrent tests are not implemented yet.

## Development environment

The flake provides LLVM Clang with libc++, CMake, Ninja, clang-format, clangd,
and nixfmt. `flake.lock` pins the package collection. No third-party runtime
library is part of the allocator interface.

```sh
cd ~/Projects/disk-space-allocator
nix develop
cmake --preset debug
cmake --build --preset debug
ctest --test-dir build/debug --output-on-failure
```

From outside the shell:

```sh
nix develop -c cmake --preset debug
nix develop -c cmake --build --preset debug
nix develop -c ctest --test-dir build/debug --output-on-failure
```

The build compiles the library and its initialization test. The test covers
valid and invalid capacities, exact initial L0/L1/L2 words, unavailable padding,
and initial accounting. The `check-interface` target also remains available to
compile the public header, including `std::expected`. The `release` presets
select an optimized build for later benchmarks.

## Public interface

Read `include/disk_space/allocator.hpp`. Every public offset and size is in
bytes. Internally, the implementation may use 32-bit block indices: the default
capacity contains 2^28 blocks. Convert to a 64-bit value before multiplying a
block index by 4096.

| Operation | Contract |
| --- | --- |
| Construct | Start with an entirely free capacity, default 1 TiB; capacity must be a positive 4 KiB multiple and at most 1 TiB. Invalid capacity throws `std::invalid_argument`; inability to create metadata throws `std::bad_alloc`. |
| `allocate(size_bytes)` | Accept 4 KiB multiples from 4 KiB through 4 MiB. Return exactly one contiguous range of exactly that size, or a typed error. Offset zero is a successful allocation. |
| `release(extent)` | Return one complete, still-live allocation from this same allocator. Cross-thread release is allowed after ownership is transferred safely. |
| `snapshot()` | Return a consistent snapshot of capacity, current use, successful operation counts, lifetime byte totals, and metadata accounting. No full bitmap scan. |
| `largest_free_extent_bytes()` | Return the exact largest contiguous free range at its observation point; return zero when entirely occupied. This diagnostic may scan the whole address pool. |

`std::expected` represents expected request errors. These declarations do not
promise `noexcept`: normal mutex acquisition and runtime failures are not
silently turned into disk-full errors. Copying and moving an allocator are
disabled so that outstanding extents have one stable owning instance.
The private implementation keeps bitmap layout, indexing, and synchronization
out of the public contract.

At this checkpoint, every declared operation has a definition.

## Initialization layout

`src/allocator_impl.hpp` contains the private members and grouping constants;
`src/allocator.cpp` contains initialization and snapshot definitions. A
read-only test accessor lets initialization tests inspect the private words
without adding bitmap inspection to the runtime API.

- L0 uses one bit per 4 KiB block. One means free; zero means allocated or
  outside the real capacity.
- L1 uses two bits for each 512-block / 2 MiB group: `00` unavailable, `01`
  partially free, `11` entirely free. Each group covers eight L0 words.
- L2 uses one bit for each 256-group / 512 MiB region. One means at least one
  underlying group has free space. Each region covers eight L1 words.
- All arrays start at zero. Initialize only real L0 blocks to one, then rebuild
  L1 and L2 from their children. Unused packed entries stay zero.
- A 70-block capacity has one full L0 word and a second word equal to `0x3f`.
  Its first L1 state is partial, because the rest of that 512-position group is
  unavailable. Its first L2 bit is one. Padding does not count as used capacity.
- Constructor state is unpublished, so initialization needs no lock. All later
  access to shared state uses the single mutable mutex. The arrays are fixed
  after initialization, so current and peak metadata estimates are equal.

The boundary tests include 1 TiB plus capacities immediately around L0-word,
L1-group, L1-word, L2-region, and L2-word boundaries. Lifetime totals and
successful-operation counts start at zero; used bytes and live allocation
counts are derived from them rather than stored redundantly.

## Allocation and release invariants

- The managed address range is `[0, capacity_bytes)`. Successful extents are
  4 KiB aligned, in bounds, and never overlap another live allocation.
- Requests need only 4 KiB alignment. An extent may cross bitmap words, L1
  groups, and L2 regions. Search must not impose extra alignment or grouping
  restrictions that hide otherwise usable contiguous space.
- Allocation is all-or-nothing. Search must finish before committing, or undo
  every temporary reservation before reporting failure. Failed requests leave
  extents, usage, lifetime totals, and successful-operation counts unchanged.
- `invalid_size` covers zero, sizes not divisible by 4 KiB, and sizes above
  4 MiB. A valid request larger than a small test capacity reports
  `no_contiguous_space`, not `invalid_size`.
- `no_contiguous_space` means that no sufficiently long free range exists at
  the operation's synchronization point. It is distinct from initialization
  failure, metadata exhaustion, or a broken invariant.
- Release rejects zero length, unaligned/out-of-range extents, lengths above
  4 MiB, and ranges containing any already-free block as `invalid_extent`.
  Validate the complete range before changing it. Bounds validation must not
  rely on an unchecked `offset + size` addition.
- Caller ownership is a precondition: release the original full extent once.
  Occupancy alone cannot identify forged subranges, a different allocator's
  coincidentally occupied range, or stale extents after address reuse. Full
  identity validation would require another contract and a metadata budget.
- Each public operation has a single logical observation/commit point. A mutex
  around search, bitmap/index updates, and counters is a suitable first
  implementation. Snapshot fields describe one consistent state.
- Construction/destruction must not overlap other calls. Destruction invalidates
  all extents from the instance. Callers synchronize transfer of their own
  extent records independently of the allocator's internal lock.

## Accounting

From an empty allocator:

- `used_bytes = total_allocated_bytes - total_released_bytes`.
- `live_allocations = successful_allocations - successful_releases`.
- `capacity_bytes - used_bytes` is total free space, not its largest contiguous
  interval.
- Lifetime totals count successful requests only. Releasing space does not
  decrease `total_allocated_bytes`.

Use 64-bit counters and keep benchmark runs within their representable range.
Failure counts belong to the workload runner; this keeps successful-operation
accounting independent of failure attempts and makes the first failing request
easy to record separately.

`metadata_bytes` is the allocator's current reserved bookkeeping memory: the
allocator/implementation objects and the allocated capacities of owned bitmap,
index, and any other bookkeeping buffers. Count reserved capacity, not merely
occupied elements. `peak_metadata_bytes` is its high-water mark. These are
accounting estimates, excluding host heap allocator overhead, the caller's
extent records, thread stacks, and process-wide RSS. Keep them distinct from an
OS memory measurement.

The public `Extent` contains two 64-bit byte values; on the intended 64-bit
platforms it is normally 16 bytes, not the earlier draft's compact 8-byte block
handle. Use its actual `sizeof` and container capacity when estimating runner
memory. A full 4 KiB-only workload has 2^28 live records: at 16 bytes each that
is 4 GiB before container slack. The runner can later choose its own compact
block-based record without changing the public interface.

## Implementation reference

The main reference is Ceph BlueStore's `BitmapAllocator`, pinned to commit
`25b650028997fdfd5c5a2ca0813d7400551929df`:

- [Public allocator contract](https://github.com/ceph/ceph/blob/25b650028997fdfd5c5a2ca0813d7400551929df/src/os/bluestore/Allocator.h)
- [Bitmap allocator wrapper](https://github.com/ceph/ceph/blob/25b650028997fdfd5c5a2ca0813d7400551929df/src/os/bluestore/BitmapAllocator.cc)
- [Hierarchical bitmap implementation](https://github.com/ceph/ceph/blob/25b650028997fdfd5c5a2ca0813d7400551929df/src/os/bluestore/fastbmap_allocator_impl.h)

Borrow the compact bitmap, hierarchical summaries, and synchronized updates.
Ceph permits multiple extents and partial allocation; this interface requires
one complete contiguous extent. Its summaries do not store exact longest-free
runs, so a complete search must still inspect partial regions and preserve runs
across group boundaries. Ceph's performance and historical memory figures are
not measurements of this project.

## Candidate's next steps

1. Implement complete contiguous-space search using hierarchical first-fit,
   then add allocation and release with synchronized bitmap/index/counter
   updates. Add the exact largest-free-extent diagnostic separately.
2. Use a small independent occupancy model to verify bounds, alignment,
   non-overlap, reuse, failure atomicity, and complete contiguous-space search.
   Include cross-word/group/region boundaries and concurrent calls.
3. Write a workload runner that records successful live allocations and deletes
   a uniformly chosen live record. Stop at the first valid allocation returning
   `no_contiguous_space`; record invalid input or internal failures separately.
4. At that failure, record `snapshot()` and `largest_free_extent_bytes()` after
   stopping and joining workload threads. For exact failure-time capacity
   comparisons, first use a single-threaded runner so that no later operation
   changes the failure state. Measure concurrent throughput separately.
5. Report utilization (`used / capacity`), cumulative successful allocated
   bytes, metadata accounting, runner memory, and process RSS separately.

Initialization tests are not evidence of allocation correctness, concurrent
allocation safety, fragmentation behavior, or throughput. There is no workload
runner or allocator performance measurement at this checkpoint.
