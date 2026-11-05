# Disk-space allocator

A C++23 library that allocates contiguous extents from the address range
`[0, 1 TiB)` in 4 KiB blocks (requests of 4 KiB to 4 MiB), with a workload runner
that measures utilization, cumulative allocated bytes, and memory when the disk
first fills. It manages addresses only: no disk I/O and no persistence. Calls are
thread-safe: `Allocator` uses one mutex; `ShardedAllocator` splits the range into
shards for concurrent callers. No third-party libraries.

**Result (1 TiB, seed 1, release build):** utilization at the first failed write is
97.5-100 % across five scenarios, four of them allocate more than 25 TiB in total
before filling, the allocator's bookkeeping is a fixed 39.2 MiB, and all five
runs take about 5.5 minutes on one core. Details in [Results](#results).

## Quick start

```sh
nix develop                      # LLVM Clang + libc++, CMake, Ninja, clang-format
cmake --preset debug && cmake --build --preset debug
ctest --test-dir build/debug --output-on-failure

cmake --preset release && cmake --build --preset release
./build/release/workload_runner --scenario all            # 1 TiB, about 5.5 minutes
./build/release/workload_runner --scenario small --capacity-gib 16 --seed 7
./build/release/policy_compare --capacity-gib 4 --seeds 5 # policy experiment
./build/release/preallocation_compare                     # preallocation experiment
```

`workload_runner` flags: `--scenario fixed-1m|small|large|uniform|bimodal|all`,
`--seed N` (default 1), `--capacity-gib G` (1..1024, default 1024), `--shards N`
(default 1 = plain `Allocator`). Peak RSS is a
per-process high-water mark, so run one scenario per process to measure it.

## Interface

`include/disk_space/allocator.hpp`; all offsets and sizes are bytes.

| Operation | Contract |
| --- | --- |
| `Allocator(capacity)` | Entirely free; capacity a positive 4 KiB multiple, at most 1 TiB (default). Invalid capacity throws `std::invalid_argument`. |
| `allocate(size)` | 4 KiB multiples from 4 KiB to 4 MiB. Returns one contiguous `Extent{offset, size}` of exactly that size, or `invalid_size` / `no_contiguous_space`. Failure changes nothing. |
| `release(extent)` | Returns a complete live extent from this allocator, once. Rejects bad geometry and any range containing a free block (`invalid_extent`) without changing state. Cannot detect forged subranges or stale extents after reuse. |
| `snapshot()` | One consistent view: capacity, used, live count, successful operation counts, lifetime totals, metadata bytes. No scan. |
| `largest_free_extent_bytes()` | Exact longest free run (uncapped); scans the whole range. A diagnostic. |

Copy and move are disabled so extents have one owning instance. `used_bytes =
total_allocated_bytes - total_released_bytes`; lifetime totals count successful
requests only.

## Design

### Data structures (all fixed-size, allocated at construction)

| Structure | Granularity | 1 TiB size | Purpose |
| --- | --- | --- | --- |
| L0 bitmap | 1 bit per 4 KiB block, 1 = free | 32 MiB | Source of truth |
| L1 | 2 bits per 512-block group: `00` used, `01` partial, `11` free | 128 KiB | Skips in the largest-free walk |
| L2 | 1 bit per 512 MiB region: any free block | 256 B | Same |
| Class index | per size class, 1 bit per group: "a free run of this class starts here", plus a summary bitmap and a count | 7 MiB + 112 KiB | Good-fit search |

**Size classes.** A free run's class keeps the top 5 bits of its length, capped at
1024 blocks: lengths 1..31 have one class each, each power of two from 32 to 1023
splits into 16 classes, and 1024+ is one class: 112 in total. A run belongs to the
group of its first block.

**Allocation policy: good fit.** For a request of n blocks:

1. In n's own class, take the lowest-address run that is at least n long (the
   class can also hold slightly shorter runs).
2. Otherwise take the lowest-address run of the smallest non-empty larger class;
   every run there fits.

It fails only when no free run of n blocks exists anywhere, so "full" keeps its
exact meaning. The chosen run is always in the same class as the best-fit run (the
shortest run of at least n blocks): if n's own class holds a fitting run, so does
the best fit; otherwise the best fit lies in the smallest non-empty larger class.
Below 1024 blocks a class spans at most 1/16 of its minimum length, so good fit
differs from best fit only within that slack, while all memory stays fixed.

**Updates.** Every L0 change refreshes, under the same lock: the touched L1
entries (at most 3), the touched L2 bits (at most 2), and the class bits of the
groups holding run starts in `[first - 1023, first + count]`. A run starting
further left that reaches the change is at least 1024 blocks long before and after,
so its class cannot change. Search is read-only; allocate and release validate
input before locking and check the whole range before changing anything.

**Concurrency.** `Allocator` holds one mutex over search, commit, and counters,
so each call has one commit point and snapshots are consistent. The measurements
below are single-threaded so the state at the first failure is exact.

Under contention one lock does not scale, so `ShardedAllocator`
(`include/disk_space/sharded_allocator.hpp`) splits the range into N `Allocator`
shards (default 16) with separate locks. Placing by "home shard first" would be
good fit inside one shard, which splits large holes while exact holes sit in other
shards; it measured 3-5 utilization points lower. Instead each allocation:

1. uses the thread's home shard if it has a run of the request's own class (the
   best class possible);
2. else checks up to 2 other shards whose published class masks show that class,
   with `try_lock`, skipping busy ones;
3. else takes the shard whose mask shows the smallest class that surely fits;
4. rarely, searches every shard under its lock, so "full" still means nothing fits.

Masks are lock-free hints (two atomic words per shard, changed only when a class
empties or fills); every choice is re-checked under the chosen shard's lock.

Throughput, total M operations/s (`./build/release/thread_scaling`, 64 GiB at
~50 % use, balanced allocate/release, 10 hardware threads):

| Threads | 1 | 2 | 4 | 8 |
| --- | --- | --- | --- | --- |
| `Allocator` (one lock) | 1.78 | 1.09 | 0.70 | 0.56 |
| `ShardedAllocator`, 16 shards | 1.89 | 2.42 | 3.14 | 2.39 |
| Home-first shards (not kept: −3 to −5 points utilization) | 2.13 | 2.16 | 3.02 | 4.80 |
| One private allocator per thread (no sharing; ceiling) | 1.81 | 3.87 | 8.64 | 11.71 |

Utilization with 16 shards, single-threaded, vs one `Allocator` (64 GiB, seed 1):
`small` 98.480 vs 98.484, `large` 97.170 vs 97.238, `uniform` 97.511 vs 97.834,
`bimodal` and `fixed-1m` equal. Cross-shard work (probes, and releases of extents
in other shards) keeps it below the private ceiling.

### Preallocation (bonus)

A file written by small interleaved appends scatters across the disk.
`AppendStream` (`include/disk_space/append_stream.hpp`) keeps a reserved window
(default 4 MiB) ahead of each object's data and hands out every append from its
front. Reserved space is tracked separately (`Snapshot::reserved_bytes`): it is
neither used nor free, so utilization counts only data. When a window runs out the
stream returns its leftover, grows in place by whatever room follows the data
(`Allocator::reserve_up_to`), else reserves a full window by good fit, then halves
of it, and finally the exact request, so an append fails only when its own size
fits nowhere. Pieces are ordinary allocations; `close()` returns the window.

`./build/release/preallocation_compare` (16 GiB, 64 interleaved writers, files
1-64 MiB, appends 4-64 KiB; runs until an append fails even after every writer
returned its window), seeds 1-3:

| Window | Utilization | Fragments per file | MiB per fragment |
| --- | --- | --- | --- |
| none | 99.99-100 % | 976-985 | 0.03 |
| 256 KiB | 95.8 % | 124-126 | 0.26 |
| 1 MiB | 98.9-99.0 % | 30-31 | 1.07 |
| **4 MiB** | **99.7 %** | **8** | **4.1** |

4 MiB windows cut fragments about 120x (an average 32 MiB file in 8 pieces) for
0.3 points of utilization. The cost comes from refills whose in-place growth
fails: they return leftovers smaller than the request, which only end-game appends
reuse, so smaller windows (more refills) lose more.

### Why good fit: measured, not assumed

The exercise weights utilization and speed with bounded memory. Each step below
was measured with the same seeds and request sequences (`run_until_full` drives
the real allocator and an extent-map simulator with identical operations).

| Policy | Utilization (4 GiB, seeds 1-5, mean) small / large / uniform / bimodal | Memory | Search |
| --- | --- | --- | --- |
| First fit (lowest address) | 95.1 / 91.7 / 91.2 / 99.5 | fixed | rescans from block 0: 134 s for `small` at 16 GiB, super-linear |
| Next fit (Ceph-style cursor) | 88.9 / 84.4 / 82.9 / 80.0 | fixed | fast |
| Best fit (exact, extent tree) | 98.4 / 95.5 / 96.1 / 99.8 | grows with free extents: ~9M at 1 TiB for `small` | fast |
| Pure TLSF class search | 79.1 / 75.8 / 75.4 / 99.5 | fixed | fast |
| **Good fit, 112 classes (this library)** | **98.4 / 95.6 / 96.3 / 99.8** | **fixed** | **fast** |

- Next fit scatters small allocations over the whole disk and breaks up the holes
  large requests need; it was implemented and rejected (branch
  `experiment/next-fit`).
- First fit packs low addresses well but splits big holes for small requests when
  an exact hole exists elsewhere; best fit avoids that, worth 3-5 points here.
- Pure TLSF rounds a request up to a class whose members all fit, skipping
  exactly-fitting holes in its own class. Checking the own class first fixes it.
- Classes trade memory for accuracy: 36 classes stay within ~2.3 points of best
  fit in the worst seed, 64 within ~0.5, 112 within ~0.4 (0.02 at 16 GiB).

The allocator and the simulator's `good_fit_own_class` are independent
implementations of the same policy; tests require identical placements.

### Why not reuse Ceph's design as is

The starting reference was Ceph BlueStore's `BitmapAllocator` (pinned to
`25b650028997fdfd5c5a2ca0813d7400551929df`). Checked against that source:

- `allocate(want, unit, max_alloc, hint, PExtentVector*)` may return several
  extents, so Ceph rarely needs one long run. This exercise requires one.
- Its L1 stores only full/partial/free states and no run lengths, and it searches
  from a `last_pos` hint (next fit), which is what this project measured above.
- Its default allocator is `hybrid` (`bluestore_allocator: hybrid`): an AVL extent
  tree with a bitmap fallback past `bluestore_hybrid_alloc_mem_cap` (64 MiB). The
  AVL allocator switches from cursor first fit to best fit when the largest free
  chunk falls below 128 KiB or free space below 4 %.

Related ideas this design draws on: Linux's free-gap search over an address-ordered
augmented tree (`rb_subtree_gap`, later the maple tree), Stephenson's "Fast Fits"
(SOSP 1983) for fast address-ordered fits, and TLSF's segregated size classes
(Masmano et al., 2004). Wilson et al. (1995) survey fragmentation by policy.

## Workload runner

`tools/workload.hpp` runs random writes and deletes until the first allocation
fails with `no_contiguous_space`. Each step deletes a uniformly chosen live record
with probability p (swap-remove, O(1)), otherwise writes a request drawn from the
scenario's size mix. Records are 8 bytes (32-bit block, 16-bit length).

| Scenario | Request sizes (4 KiB blocks) | p | Models |
| --- | --- | --- | --- |
| `fixed-1m` | 256 | 0.49 | fixed-size chunk store |
| `small` | uniform 1-16 | 0.45 | small files, metadata |
| `large` | uniform 256-1024 | 0.49 | video, backup chunks |
| `uniform` | uniform 1-1024 | 0.49 | no particular pattern |
| `bimodal` | 90 % 1-4, 10 % 1024 | 0.49 | mostly tiny, some 4 MiB |

Usage grows by (1 - 2p) mean requests per step while (1 - p) is allocated, so at
full `total_allocated ≈ (1 - p) / (1 - 2p) × used`: 25.5 for p = 0.49 and 5.5 for
p = 0.45. The runner prints the measured ratio next to this prediction as a
self-check; it converges as capacity grows (±25 % at 1 GiB, ±4 % at 64 GiB).
`small` uses p = 0.45 to bound its step count.

### Results

1 TiB (2^28 blocks), seed 1, one scenario per process, release build, commit
`84d965b`; a rerun on the final commit reproduced every allocation result exactly. "Full" is the first valid request
that found no contiguous space; utilization is used / capacity at that moment.

| Scenario | Utilization | Allocated total | total/used (predicted) | Allocations | Releases | Failing request | Largest free at full | Time |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `fixed-1m` | 100.000 % | 25.63 TiB | 25.63 (25.50) | 26.9 M | 25.8 M | 1024 KiB | 0 | 28.7 s |
| `small` | 98.472 % | 5.42 TiB | 5.50 (5.50) | 171.2 M | 140.1 M | 52 KiB | 48 KiB | 188.5 s |
| `large` | 97.463 % | 25.00 TiB | 25.65 (25.50) | 10.5 M | 10.1 M | 3796 KiB | 3540 KiB | 15.2 s |
| `uniform` | 98.300 % | 25.28 TiB | 25.71 (25.50) | 13.2 M | 12.7 M | 4064 KiB | 3776 KiB | 20.5 s |
| `bimodal` | 99.986 % | 25.56 TiB | 25.57 (25.50) | 65.6 M | 63.0 M | 4096 KiB | 2080 KiB | 67.2 s |

Memory, kept separate because they measure different things:

| Scenario | Allocator metadata (`snapshot`) | Runner records (vector capacity) | Process peak RSS (OS) |
| --- | --- | --- | --- |
| `fixed-1m` | 39.2 MiB | 8 MiB | 54.9 MiB |
| `small` | 39.2 MiB | 256 MiB | 281.9 MiB |
| `large` | 39.2 MiB | 4 MiB | 48.2 MiB |
| `uniform` | 39.2 MiB | 4 MiB | 48.9 MiB |
| `bimodal` | 39.2 MiB | 32 MiB | 67.8 MiB |

Peak RSS is an OS measurement and varies between runs: `small` measured 281.9 MiB
here and 395.5 MiB in a rerun on the final commit with identical allocator results,
most likely while the record vector grows from 128 to 256 MiB (old and new buffers
both alive during the copy).

The allocator's 39.2 MiB is L0 (32 MiB) plus the class index (7.1 MiB) plus L1/L2,
the same in every scenario and at every fill level. Runner records are 8 bytes
each; `small` keeps about 31 M live records at full.

Reading the numbers:

- Each failure is genuine: the failing request is larger than the largest free
  run left (e.g. `uniform` failed a 4064 KiB request with 3776 KiB the longest).
- Mixes containing small requests (`small`, `bimodal`) fill almost completely:
  small requests keep filling holes. `large` is lowest because 1-4 MiB requests
  cannot use holes below 1 MiB.
- The measured total/used is within 0.8 % of (1 - p) / (1 - 2p) at 1 TiB, so the
  runner's delete probability behaves as designed.
- Throughput is 1.3-1.9 M operations/s single-threaded, including the runner.

## Tests

Behaviors were written test-first where a stub could show the failure, and every
test is checked against an independent brute-force model or the policy simulator.
Each decision was then hand-mutated to confirm some test fails (tests that passed
on first run, such as the class index and concurrency tests, were validated this
way); equivalent mutants are explained in commit messages.

| Test | Covers |
| --- | --- |
| `allocator_initialization` | 17 capacities around word/group/region edges, invalid capacities |
| `allocator_search` | free-space walk and largest free extent vs brute force, boundary layouts |
| `allocator_allocate` | input errors, accounting, failure atomicity, summary refresh, random layouts vs the policy model |
| `allocator_release` | reuse, merge, all invalid extents, 20k random mixed operations vs the model |
| `allocator_size_class` | class rule and per-group classes vs brute force |
| `allocator_class_index` | incremental index equals a rebuild after every random step |
| `allocator_good_fit` | search equals the simulator on 40 random layouts |
| `allocator_concurrency` | 8 threads, no overlapping extents (atomic ownership map), consistent snapshots, summaries intact |
| `allocator_reservation`, `append_stream` | reservation accounting, in-place and exact placement, misuse; stream contiguity, in-place refill, halving, zero window == allocate |
| `sharded_allocator` | shard geometry, "full" only when every shard fails, each shard-choice path (over all placements), 1 shard == plain allocator, 8-thread stress |
| `workload`, `extent_sim` | runner semantics; simulator equals the allocator exactly |

UBSan: configure `build/ubsan` with `-fsanitize=undefined
-fno-sanitize-recover=all` (see `AGENTS.md`). ASan and TSan could not run on the
development machine (macOS, Darwin 27): even an empty program hangs under ASan and
crashes under TSan, with both the flake's clang and Apple clang 17. The
concurrency test instead checks non-overlap with an atomic ownership map; removing
the allocate lock makes it crash on every run.

## Limitations

- Concurrency: `ShardedAllocator` reaches 3.1 M operations/s with 4 threads and
  2.4 with 8, about 4x one lock but well below the no-sharing ceiling, because
  keeping good fit's class choice needs some cross-shard work. Extents never cross
  a shard edge, and under concurrency "full" is checked shard by shard, not at one
  instant.
- Addresses only, no persistence or crash consistency.
- `release` trusts ownership by design: it detects free blocks in the range (e.g. a
  double release before reuse) but not a forged subrange or a stale extent after the
  space was reused. A start bitmap would catch subranges for +32 MiB; stale extents
  of identical geometry need per-allocation identity, which breaks fixed memory.
- Memory is fixed but linear in capacity (~39 MiB per TiB); an extent tree would be
  smaller on a nearly empty disk and larger on a fragmented one.
