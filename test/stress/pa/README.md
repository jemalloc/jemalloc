# Page allocator trace replay

Capture the page allocator (PA) requests from one service process, then replay
the same workload with different allocator settings. Each request can go to
the hugepage allocator (HPA) or the classic page allocator (PAC). The trace
records the original outcome for comparison. Replay lets jemalloc choose
again, including hits in the small extent cache (SEC).

## Capture and preprocess

Build the service's jemalloc with `--enable-experimental-sdt`. From the
jemalloc checkout, build the tools with `make tests_pa`. The replay build
can have probes disabled. Use the path to the mapped shared library, or the
executable for a statically linked service.

```bash
pa=test/stress/pa
sudo bpftrace -q -p "$PID" "$pa/collect_pa.bt" /path/to/libjemalloc.so.2 > raw.csv
{ head -n 1 raw.csv; tail -n +2 raw.csv | LC_ALL=C sort -s -t, -k3,3n; } > sorted.csv
"$pa/pa_data_preprocessor" pa sorted.csv replay.csv
```

Stop capture with Ctrl-C. Check bpftrace stderr for lost events before using
the results. Sort by timestamp, preserving ties. The timestamp is in column
3 for PA and HPA traces and column 4 for legacy SEC traces.

Use one process per trace because the preprocessor pairs events by extent
base address. It publishes the replay file only after processing the complete
trace. It skips frees and resizes whose allocation predates capture, counts failed
allocations separately, and rejects inconsistent lifetimes. Discard a capture
with lost events or a failed preprocessing step. Inserting an assumed free
would bias the measured lifetimes. A loss can also go undetected.

## Compare configurations

Record the service's effective settings in a separate text file, for example
`service.conf`. Use jemalloc's `key:value` syntax, with commas or newlines
between settings. Lines can contain `#` comments. The following example
assumes 4 KiB pages and cache-oblivious padding.

```text
page_size:4096,hugepage_size:2097152,cache_oblivious:true
disable_large_size_classes:true,system_thp_mode:madvise
narenas:8,oversize_threshold:8388608
hpa:true,hpa_slab_max_alloc:131072
hpa_sec_nshards:2,hpa_sec_max_alloc:32768,hpa_sec_max_bytes:262144
dirty_decay_ms:10000,muzzy_decay_ms:0
```

Leave the JET allocator hosting the benchmark at its defaults with HPA and
background threads off. Keep `timer_scale`, `retain` and
`lg_extent_max_active_fit` at their build defaults. The benchmark reads the
service file first, then applies command-line overrides in order, independent
of where `--config` appears. Save the effective settings printed at startup.

```bash
"$pa/pa_microbench" --config service.conf --coverage baseline.csv -o arenas.csv replay.csv
"$pa/pa_microbench" --config service.conf --shard-sets '4|4|4|4' \
    --coverage routing.csv -o sets.csv replay.csv
"$pa/pa_microbench" --config service.conf --shard-sets '4|4|4|4' \
    --hpa-slab-max-alloc 1048576 --override hpa_sec_nshards:0 \
    --coverage expanded.csv -o expanded-sets.csv replay.csv
```

The HPA limit applies to large extent size, including padding. Small-object
slabs can bypass the limit up to a huge page. Usable size selects the set.
Each layout entry gives the number of shards for a band. The upper bounds
are 4, 8, 16, 32, 64, 128, 256 and 512 KiB, then one huge page.
Zero or omitted entries join the preceding set. An automatic arena selects
`arena_ind % nshards` within its set. The owning shard handles subsequent
resizes and frees. Manual arenas retain their own HPA.

- `--override` accepts comma-separated options. `--shard-sets` enables HPA
  and the specified layout. `-p` (`--hpa-only`) disables the HPA SEC and
  `-s` (`--sec`) enables it.
  PAC can still serve requests in either mode.
- `-n N` maps recorded arena indices modulo N. By default replay keeps the
  original indices. Set `narenas` to identify automatic arenas. An enabled
  `oversize_threshold` reserves one additional index before manual arenas.
  Without `narenas`, replay treats all input arenas as automatic.
- Other supported settings include `hpa_shard_sets`, `hpa_shard_sets_nshards`,
  `hpa_hugification_threshold`, `hpa_purge_threshold` (both also accept the
  `_ratio` suffix), `hpa_dirty_mult`, `hpa_hugify_style`, `hpa_hugify_sync`,
  `hpa_hugify_delay_ms`, `hpa_min_purge_interval_ms` and
  `experimental_pac_sec_{nshards,max_alloc,max_bytes}`.
- Omitted allocator options use jemalloc defaults, with HPA enabled for the
  benchmark. Set `hpa:false` for a PAC-only baseline. Match the service's page
  and huge page sizes, padding and size classes. The optional `page_size`,
  `hugepage_size`, `cache_oblivious` and `disable_large_size_classes`
  settings check compatibility.
  Unknown options are errors.
- `system_thp_mode` models the service kernel's transparent huge page setting
  (`madvise` by default, `always`, or `never`). It also resolves the `auto`
  hugify style. The replay accepts `experimental_hpa_start_huge_if_thp_always`
  and `experimental_hpa_enforce_hugify`.

To reproduce the former benchmark settings on a 2 MiB huge page build, use
this configuration.

```text
hpa_slab_max_alloc:131072,hpa_hugification_threshold:1761607
hpa_dirty_mult:0.30,hpa_hugify_delay_ms:7804,hpa_min_purge_interval_ms:5000
hpa_purge_threshold:2097152,hpa_hugify_style:eager
oversize_threshold:0,dirty_decay_ms:-1,muzzy_decay_ms:-1
```

## Compare fragmentation

Check the baseline first. `--coverage FILE` counts successful initial requests
and extent bytes per usable-size band and in an `all` row. Compare `hpa_count`
and `hpa_bytes` with `source_hpa_count` and `source_hpa_bytes` in each band.
Investigate discrepancies before comparing policies. Empty source columns
mean the trace has no allocator outcomes. Divide by `alloc_count` or
`alloc_bytes` to measure coverage, including requests above a huge page.

`-o FILE` samples every `-i N` events and at the end, once per snapshot.
Use `-i 0` for the final snapshot only. Group by `operation_count`, then by
the pair `(set_id, shard_id)`.

| set_id | shard_id | Activity |
| --- | --- | --- |
| -1 | Arena index | Standalone arena, including both allocators |
| -2 | Arena index | PAC in an automatic arena using shard sets |
| 0 or higher | Shard index within that set | HPA in the specified set |

Sum bytes over **all** rows at each snapshot. For identical input,
`active_bytes` should agree across runs and equal `hpa_active_bytes` plus
`pac_active_bytes`. These are live extents, including padding and entire
small-object slabs. Counts are cumulative. `elapsed_ns` starts at the first
replayed event. Event intervals may span very different amounts of time.

For HPA packing, compute unused bytes in nonempty pageslabs as
`(total_pageslabs - empty_pageslabs_total) * hugepage_size - hpa_active_bytes - hpa_sec_bytes`.
The SEC holds freed and prefetched extents. Report that cost separately.
`dirty_bytes` is HPA dirty space and can overlap the unused space. PAC dirty,
muzzy and cached bytes are separate columns. A build with `--disable-stats`
leaves the detailed fullness and hugification counts blank. Use a stats build
for the packing calculation. These figures describe allocator state and
cannot predict process RSS.

## What replay models

- Replay starts empty. Extents live before capture are missing. Capture a
  warm-up period and exclude it from comparisons. Use the same sorted trace,
  build and sampling interval for all policies.
- Replay runs serially. The captured thread ID deterministically selects a
  preferred SEC shard for each allocator. This models affinity without
  reproducing the service's random choices or lock contention. Traces without
  thread IDs share one preference. Prefetching still uses the real SEC.
- HPA maintenance runs inline on trace time. The first purge interval starts
  at time zero. PAC decay uses stable per-arena jitter and checks on each
  arena event. Application accesses, arena tick sampling and background
  threads are absent. HPA advice is modeled as successful, so hugification
  counters describe policy decisions, including when `hpa_hugify_sync` is on.
- With retained mappings, replay aligns fresh PAC regions to the largest
  alignment requested in their arena. This keeps split offsets independent
  of address randomization. It can reduce alignment waste for unusually
  large alignments. Guarded requests still reserve guard space. Replay
  does not rely on kernel protection of those pages.
- A recorded in-place resize stays with its owner when possible. If blocked,
  replay allocates a page-aligned replacement in the same arena with the
  recorded zero flag, then frees the old extent. The trace lacks resize
  alignment and whether the caller permits moves. `resize_moves` counts these
  approximations on the destination row. They affect allocation and free
  counters and leave initial-request coverage unchanged. Moves in the service
  already appear as separate allocation and free events. Replay cannot give
  a new layout credit for avoiding those moves. The service may also move
  to the caller's arena or the oversize arena instead of the original one.

## Probe and file formats

The five PA probes replace the physical HPA operation probes. Allocation
and deallocation now follow PA lifetimes, including SEC hits. Prefetching
extra extents produces no extra PA requests. `pa_expand` and `pa_shrink`
report successful in-place changes. `pa_alloc_err` reports a final failure
after fallback. The old `hpa_dalloc_err` recorded an internal rollback that
could still be followed by a successful allocation.

| USDT argument | Meaning |
| --- | --- |
| 0 | Arena index, including when HPA shards are shared |
| 1 | Stable extent base address, zero on failure |
| 2 | Extent size in bytes, new size on resize |
| 3 | Arena active pages after the operation, previously pageslab active pages |
| 4 | Extent serial, equal to the pageslab age for HPA, zero on failure |
| 5 | Usable size, including the region size for a slab |
| 6 | Requested alignment for allocation or failed allocation, otherwise zero |
| 7 | Flags with slab in bit 0, zero in bit 1 and guarded in bit 2 |
| 8 | Observed allocator with 0 for PAC, 1 for HPA and 2 for failure |

The collector matches the private namespace on the four operation names.
The error probe is unprefixed. It keeps the original PA CSV prefix, extracts
the slab flag as `is_frequent` and appends the request fields and thread ID.

```text
arena_ind,addr,nsecs,probe,size,usize,is_frequent,alignment,zero,guarded,pai,tid
shard_ind,operation,size_or_alloc_index,nsecs,is_frequent,usize,resize_size,alignment,zero,guarded,pai,tid
```

The second line is the normalized replay header. Operation 0 allocates the
given extent size. Operations 1 and 2 free and resize the zero-based allocation
index. Only resize records have a nonzero `resize_size`.

The preprocessor also accepts 7- and 11-column `pa` inputs, `hpa`, `sec` and
six-column `hpa-usize` traces. For `hpa-usize`, pass the source page size as
an optional fourth argument (default 4096). Physical HPA traces lack SEC hits
and may already encode a set-local shard index. Five-column `hpa` inputs
treat every request as a slab, bypassing the large extent limit. They lack
the usable sizes required to replay resizes. Legacy `hpa` and `sec` skip
resize and unknown probes and SEC misses. When an address repeats without
a free, the next free refers to the latest allocation and earlier allocations
remain live. The preprocessor reports these losses. Use full PA traces for
fragmentation measurements. Legacy replay rows with four through seven
fields default to page alignment, no zeroing and no guards.
Shard-set experiments require a usable-size column.

Run `python3 test/stress/pa/test_pa_trace.py /path/to/build` to test capture
format handling and replay on a default 4 KiB page build.
