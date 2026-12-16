# Page Allocator (PA) Microbenchmark Suite

This directory contains a comprehensive microbenchmark suite for testing and analyzing jemalloc's Page Allocator (PA) system, including the Hugepage-aware Page Allocator (HPA), Page Allocator Classic (PAC), and Small Extent Cache (SEC) components.

## Overview

The PA microbenchmark suite consists of two main programs designed to preprocess allocation traces and replay them against jemalloc's internal PA system to analyze memory usage, fragmentation, and allocation patterns.

From the jemalloc checkout, replay the [PA trace](#trace-collection) in `pa.csv`.

```bash
make tests_pa
./test/stress/pa/pa_data_preprocessor pa.csv trace.csv
./test/stress/pa/pa_microbench -o stats.csv trace.csv
```

## Architecture

### PA System Components

The Page Allocator sits at the core of jemalloc's memory management hierarchy:

```
Application
    ↓
Arena (tcache, bins)
    ↓
PA (Page Allocator) ← This is what we benchmark
    ├── HPA (Hugepage-aware Page Allocator)
    └── PAC (Page Allocator Classic)
    ↓
Extent Management (emap, edata)
    ↓
Base Allocator
    ↓
OS (mmap/munmap)
```

### Microbenchmark Architecture

```
Raw Allocation Traces
    ↓
[pa_data_preprocessor] ← Preprocesses and filters traces
    ↓
CSV alloc/dalloc/resize Files
    ↓
[pa_microbench] ← Replays against real PA system
    ↓
HPA and PAC Statistics
```

## Programs

### 1. pa_data_preprocessor

A C++ data preprocessing tool that converts raw allocation traces into a standardized CSV format suitable for microbenchmarking.

**Purpose:**
- Parse and filter raw allocation trace data
- Convert PA events to replay CSV
- Match allocations, resizes, and frees by extent address

### 2. pa_microbench

A C microbenchmark that replays allocation traces against jemalloc's actual PA system and collects HPA and PAC statistics.

**Purpose:**
- Initialize real PA infrastructure (HPA, PAC, SEC, base allocators, emaps)
- Replay allocations, resizes, and frees from CSV traces
- Measure memory usage and fragmentation
- Compare per-arena HPA shards with shared HPA shard sets
- Generate detailed HPA internal statistics

**Key Features:**
- **Real PA Integration** uses jemalloc's PA implementation with a clock driven by trace timestamps.
- **Multi-shard Support**: Tests allocation patterns across multiple PA shards
- **Statistics Output** includes per-shard statistics and HPA coverage by usable size.
- **Configurable Intervals**: Customizable statistics output frequency (`-i/--interval`)

## Building

### Compilation

```bash
# Build both PA microbenchmark tools
cd /path/to/jemalloc
make tests_pa
```

This creates:
- `test/stress/pa/pa_data_preprocessor` - Data preprocessing tool
- `test/stress/pa/pa_microbench` - PA microbenchmark

Run `python3 test/stress/pa/test_pa_trace.py .` to test both tools on a 4 KiB page build.

## Trace Collection

Build the service's jemalloc with `--enable-experimental-sdt` and trace one PID with an external collector.
For example, use [libbpf's `bpf_program__attach_usdt`](https://libbpf.readthedocs.io/en/latest/api.html) to attach to the five `jemalloc:pa_extent_*` probes in [src/pa.c](../../../src/pa.c).
Discard captures with lost events or failed argument reads.

Use this header and stable-sort rows by `nsecs` (column 3). See the [example traces](test_pa_trace.py).

```text
arena_ind,addr,nsecs,probe,size,usize,is_frequent,alignment,zero,guarded,pai,tid
```

Use `pa_alloc`, `pa_alloc_err`, `pa_dalloc`, `pa_expand` or `pa_shrink` for `probe`.
Decode flags using `pa_probe_flags` and `pa_probe_alloc_flags`. The slab bit maps to `is_frequent`.
`pai` is 0 for PAC, 1 for HPA and 2 for failure.
For frees and resizes, leave `usize` empty and set `alignment` to zero.

## Usage

### Data Preprocessing

```text
./test/stress/pa/pa_data_preprocessor input.csv replay.csv
```

The preprocessor uses live addresses to order tied events. Consecutive grows or shrinks of one live extent visit the nearest size first.
Ambiguous ties, including multiple resizes with address reuse, fall back to file order.
The preprocessor counts and skips failed allocations and unmatched frees or resizes.
Attaching after startup misses live extents. To measure absolute live bytes, include the history that created them or seed the window with those allocations at their current sizes.

### Microbenchmark Execution

```bash
# Run with the default settings
./test/stress/pa/pa_microbench -o stats.csv trace.csv

# Run without the HPA SEC
./test/stress/pa/pa_microbench --override hpa_sec_nshards:0 -o stats.csv trace.csv

# Show help
./test/stress/pa/pa_microbench -h
```

### Comparing HPA Shard Sets

Save the service's [PA settings](pa_config.c) in `service.conf`, using commas or newlines between options.
Keep HPA and background threads disabled in the benchmark's own `MALLOC_CONF` (`JE_MALLOC_CONF` for a `je_` prefix).

```text
narenas:8,hpa:true,hpa_slab_max_alloc:65536
hpa_sec_nshards:2
```

```bash
./test/stress/pa/pa_microbench --config service.conf --coverage baseline.csv -o arenas.csv trace.csv
./test/stress/pa/pa_microbench --config service.conf --shard-sets '4|0|2' --coverage routing.csv -o sets.csv trace.csv
```

Replay starts with jemalloc defaults, HPA enabled and `system_thp_mode:madvise`.
It loads `--config` first, then applies command-line overrides in order.

`--shard-sets` specifies shard counts for usable-size bands ending at 4, 8, 16, 32, 64, 128, 256 and 512 KiB, then one huge page.
Zero or omitted entries join the preceding set. In `4|0|2`, sizes through 8 KiB share four shards and larger eligible sizes share two.
`--hpa-slab-max-alloc` limits large extent size in bytes including padding. Small-object slabs can bypass that limit up to a huge page.

Automatic arenas select a shard by `arena_ind % nshards`. Manual arenas keep their own HPA.
Supply `narenas` and `oversize_threshold` to identify manual arenas. Without `narenas`, replay treats all arenas as automatic.
Replay uses default extent hooks. The trace omits per-arena hooks, so manual arenas can differ in HPA eligibility.
`-n N` overrides `narenas` and maps recorded arena indices modulo N to N automatic arenas.

### Interpreting Results

Use `--coverage` to check the baseline against the service. Compare `hpa_count` and `hpa_bytes` with `source_hpa_count` and `source_hpa_bytes` by usable-size band.
Coverage counts successful initial allocations only.

`-o` records statistics every `-i N` events and at the end. Use `-i 0` for the final snapshot only.
Use distinct, writable regular files for `-o` and `--coverage`. Replay rejects symlinks.
Replay checks both writes, then replaces each file atomically. Use the pair only after a successful exit.
If the second rename fails, statistics have been updated and coverage is unchanged.
An interrupted run can leave temporary files named `<output>.XXXXXX` in the destination directories.
Sum `active_bytes` over all rows at each `operation_count`. The sum should agree across layouts.

| `set_id` | `shard_id` | Activity |
| --- | --- | --- |
| -1 | Arena index | Standalone arena, including both allocators |
| -2 | Arena index | PAC in an arena using HPA shard sets |
| 0 or higher | Shard index within that set | HPA in the specified set |

With statistics enabled, unused space in nonempty HPA pageslabs is
`(total_pageslabs - empty_pageslabs_total) * hugepage_size - hpa_active_bytes - hpa_sec_bytes`.
Track cached bytes separately. HPA dirty bytes can overlap unused space.
The `hpa_sec_*` and `pac_sec_*` counters report cumulative hits, misses, flushes on free and overfills, even with `--disable-stats`.

Replay starts empty and runs serially on trace time. Exclude a warm-up period.
Thread IDs select stable SEC shards. Replay assumes HPA advice succeeds and aligns fresh retained PAC mappings, which can reduce alignment waste.
For positive decay times, replay checks deferred work on every event. The service uses a ticker, so dirty and muzzy page counts and reuse can differ.
Replay runs without background work, so `experimental_hpa_sec_trim` has no effect.
These statistics describe allocator state and cannot predict process RSS.

Check `resize_moves` for in-place resizes that required a page-aligned replacement in the same arena during replay.
For a zeroed expansion, the replacement requests zeroing from PA only when its usable size reaches `calloc_madvise_threshold` (default 8 MiB). Initial allocations retain the recorded PA flag.
Moves in the service already appear as separate allocations and frees. Replay cannot tell whether a layout could have avoided them.
