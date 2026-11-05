# AGENTS.md

Guidance for coding agents working in this repository. Keep this file short and
stable: commands, file roles, terms, invariants, and working agreements. Do not
record progress here; progress lives in `README.md` ("This checkpoint …") and
`git log`.

## Project

A C++23 library that allocates contiguous extents from the address range
`[0, 1 TiB)` in 4 KiB blocks (requests 4 KiB to 4 MiB), plus a workload runner
that measures utilization at the first failed allocation, cumulative allocated
bytes, and memory. Addresses only: no disk I/O, no persistence. `README.md` is
the authoritative public contract; read it before changing behavior.

## Commands

All tools come from the flake; run everything inside `nix develop`.

```sh
nix develop -c cmake --preset debug
nix develop -c cmake --build --preset debug
nix develop -c ctest --test-dir build/debug --output-on-failure

# UBSan (must pass)
nix develop -c cmake -S . -B build/ubsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  "-DCMAKE_CXX_FLAGS=-fsanitize=undefined -fno-sanitize-recover=all"
nix develop -c cmake --build build/ubsan
nix develop -c ctest --test-dir build/ubsan --output-on-failure

# Measurements (release build; one scenario per process for peak RSS)
nix develop -c cmake --preset release
nix develop -c cmake --build --preset release
./build/release/workload_runner --scenario all --capacity-gib 1024   # ~5.5 min
./build/release/policy_compare --capacity-gib 4 --seeds 5
./build/release/thread_scaling
./build/release/preallocation_compare

# Formatting (must report nothing)
nix develop -c clang-format --dry-run src/* tools/* tests/* experiments/*
```

Check the build's exit status separately from the test run. Piping build output
through `grep` has hidden a failed build before, so ctest ran a stale binary.
Rebuild after switching branches before measuring: `build/release` keeps the
binary of whatever was built last.

## Layout

| Path | Role |
| --- | --- |
| `include/disk_space/allocator.hpp` | Public API: `Allocator`, `Extent`, errors, `Snapshot`. PImpl. |
| `include/disk_space/sharded_allocator.hpp`, `src/sharded_allocator.cpp` | `ShardedAllocator`: N `Allocator` shards; size-class shard choice via lock-free class masks. |
| `include/disk_space/append_stream.hpp`, `src/append_stream.cpp` | `AppendStream`: preallocating windows over `reserve`/`reserve_up_to`/`allocate_from`. |
| `src/allocator_impl.hpp` | Private `Allocator::Impl`: layout constants, L0/L1/L2 arrays, counters, mutex. |
| `src/allocator.cpp` | Initialization, summary and class-index refresh, good-fit search, free-space walk (largest run), range helpers, public operations. |
| `tools/workload.{hpp,cpp}` | Workload core: scenarios, live records, `run_until_full`. Public allocator API only. |
| `experiments/` | Policy simulator (`ExtentSim`), `policy_compare`, and `thread_scaling` (lock throughput). Not part of the library. |
| `tests/allocator_test_access.hpp` | Test-only friend accessor (read layout, replace L0). Never used by the library. |
| `tests/<unit>_test.cpp` | One executable per unit; register with `add_allocator_test(<unit>)` in `CMakeLists.txt`. |

## Glossary

- **Block**: 4 KiB, the allocation unit. Default capacity is 2^28 blocks.
- **Extent**: `{offset_bytes, size_bytes}`, a half-open contiguous byte range.
- **L0**: one bit per block, packed into `uint64_t` words. Bit 0 is the lowest address.
- **Group**: 512 blocks (8 L0 words). **L1** holds 2 bits per group:
  `00` unavailable, `01` partial, `11` free.
- **Region**: 256 groups = 131072 blocks = 512 MiB. **L2** holds 1 bit per region:
  any free block below.
- **Run**: maximal stretch of consecutive free blocks. It may cross word, group,
  and region boundaries.
- **Size class**: a run length keeps its top 5 bits, capped at 1024 blocks: 1..31
  exact, 16 classes per power of two up to 1023, and 1024+ (112 classes).
- **Good fit** (the allocation policy): the lowest-address run in the request's own
  class that is long enough; else the lowest-address run of the smallest non-empty
  larger class. Measured within ~0.4 utilization points of best fit.
- **Class index**: per class, a bitmap over groups where a run of that class starts,
  plus a summary bitmap and a count.
- **Full**: an allocation of valid size returned `no_contiguous_space`.
- **Utilization**: used bytes divided by capacity at that moment.

## Invariants

- L0 bit 1 means free. Bits beyond capacity stay 0 forever.
- Every L0 change refreshes the touched L1 entries, then the touched L2 bits
  (bottom-up), then the class index, under the same lock. Use
  `refresh_summaries(first, count)`: at most 3 groups and 2 regions for L1/L2, and
  the groups holding run starts in `[first - 1023, first + count]` for classes.
- `experiments/extent_sim.hpp` (`good_fit_own_class`, sub_bits 4) is the policy
  model: allocator placements must equal it exactly. Change both together.
- Search (`find_good_fit`) is read-only. Allocation and release check the whole
  request before changing anything, so a failure leaves all state unchanged.
- Validate input before taking the lock; inside, trust it.
- Range work goes through `for_each_l0_segment` and `word_mask`. Do not add another
  word-splitting loop.
- `1 << 64` is undefined behavior: `word_mask` spells out the full-word case.
- Bounds checks use `size > capacity - offset`, never `offset + size`.
- On macOS `std::size_t` and `std::uint64_t` are distinct types. Give `std::min`
  and `std::max` an explicit template argument or matching operand types.
- One mutex guards each `Allocator`. `ShardedAllocator` must keep good fit's class
  choice across shards (home-first sharding measured 3-5 points lower): anything it
  reads without a lock (class masks) is a hint, re-checked under the chosen shard's
  lock before committing. Measure utilization single-threaded.
- Reserved space (`reserved_bytes`) is neither used nor free; utilization counts
  only data. A window is the caller's to return (`release_reservation`).
- `release` trusts ownership by design: it rejects ranges with free blocks, not
  forged subranges or stale extents after reuse (a start bitmap would cost +32 MiB).

## Working agreements

- The owner is learning this domain. Reply in Chinese. Explain the design of a unit
  before writing it, deliver one small verified unit at a time, then stop for review.
- Follow `~/.codex/skills/ub-mode/SKILL.md`. In particular:
  - TDD: write the test, watch it fail for the expected reason (a stub, not a compile
    error), then implement.
  - Pair targeted boundary cases with a randomized comparison against a brute-force
    model, using a fixed seed that is printed on failure.
  - Mutation check: break each decision by hand and confirm a test fails. Judge a
    mutant by its exit status, because a crash prints no `FAIL` line. Explain any
    equivalent mutant instead of deleting the check.
- Do not modify the sibling project `~/Projects/alcida`.
- Commit small, ordered units using Conventional Commits: `type(scope): summary`
  with type `feat`, `fix`, `test`, `refactor`, `perf`, `docs`, `build`, or `chore`.
  The body states why, what changed, and how it was verified.

## Known issues

- Sanitizer runtimes other than UBSan do not work on this machine (Darwin 27): an
  empty `int main() {}` hangs under ASan and segfaults under TSan with the flake's
  clang; Apple clang 17's TSan aborts with "interceptors not installed" even with
  `DYLD_INSERT_LIBRARIES`. Concurrency is covered by `allocator_concurrency`
  (atomic ownership map; it crashes every time the allocate lock is removed).
- Rejected alternatives, with data in git history: next fit (`experiment/next-fit`,
  -5 to -20 utilization points), first fit (-3 to -5 points vs best fit and
  super-linear search time), pure TLSF class search (75-79% utilization).
