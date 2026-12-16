#!/usr/bin/env python3
"""Check PA trace preprocessing and replay using the given build directory."""
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

build = Path(sys.argv[1]).resolve()
tools = build / "test/stress/pa"
defs = (build / "include/jemalloc/internal/jemalloc_internal_defs.h").read_text()
if "#define DYNAMIC_PAGE_SIZE" in defs:
    page_size = os.sysconf("SC_PAGE_SIZE")
else:
    page_size = 1 << int(defs.split("#define LG_PAGE ")[1].split()[0])
hugepage_size = 1 << int(defs.split("#define LG_HUGEPAGE ")[1].split()[0])
if page_size != 4096:
    print("Skipping PA trace tests. Fixtures require 4 KiB pages.")
    sys.exit(0)
prefix = re.search(r'^#define JEMALLOC_CPREFIX "([^"]*)"', defs, re.MULTILINE)
conf_name = (prefix[1] if prefix else "") + "MALLOC_CONF"
env = dict(os.environ, MALLOC_CONF_TEST="")
env[conf_name] = "hpa:false,background_thread:false,cache_oblivious:true"
header = ("arena_ind,addr,nsecs,probe,size,usize,is_frequent,"
          "alignment,zero,guarded,pai,tid\n")


def run(command, success=True, conf=None):
    run_env = env.copy()
    if conf is not None:
        run_env[conf_name] += "," + conf
    result = subprocess.run(command, env=run_env, text=True, capture_output=True)
    assert result.returncode >= 0 and (result.returncode == 0) == success, (
        result.stdout + result.stderr
    )
    return result


def read_rows(path):
    with path.open() as file:
        return list(csv.DictReader(file))


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    raw, replay, stats = (root / name for name in ("raw.csv", "replay.csv", "stats.csv"))
    config, coverage = root / "service.conf", root / "coverage.csv"
    preprocess = [tools / "pa_data_preprocessor", raw, replay]
    bench = [tools / "pa_microbench", "-o", stats]
    bench_no_hpa_sec = bench + ["--override", "hpa_sec_nshards:0"]
    run([tools / "pa_microbench", "--help"], conf="hpa:true")
    run([tools / "pa_microbench", "--config"], success=False)

    # A failed request has no extent and must not consume an allocation index.
    raw.write_text(header +
                   "0,0,1,pa_alloc_err,45056,40960,0,64,0,0,2,1\n"
                   "0,4096,2,pa_alloc,45056,40960,0,64,0,0,1,1\n"
                   "0,4096,3,pa_shrink,24576,,0,0,0,0,1,1\n"
                   "0,4096,4,pa_expand,36864,,0,0,0,0,1,1\n"
                   "0,1048576,5,pa_alloc,69632,65536,0,64,0,0,0,1\n"
                   "0,2097152,6,pa_alloc,135168,131072,0,64,0,0,0,1\n"
                   "0,4096,7,pa_dalloc,36864,,0,0,0,0,1,1\n"
                   "0,1048576,8,pa_dalloc,69632,,0,0,0,0,0,1\n"
                   "0,2097152,9,pa_dalloc,135168,,0,0,0,0,0,1\n")
    run(preprocess[:-1] + [raw], success=False)
    mask = os.umask(0o027)
    try:
        result = run(preprocess)
    finally:
        os.umask(mask)
    assert replay.stat().st_mode & 0o777 == 0o640
    replay.chmod(0o600)
    run(preprocess)
    assert replay.stat().st_mode & 0o777 == 0o600
    assert "Failed PA allocations: 1" in result.stdout
    rows = read_rows(replay)
    assert [r["operation"] for r in rows] == ["0", "2", "2", "0", "0", "1", "1", "1"]
    assert [r["size_or_alloc_index"] for r in rows[-3:]] == ["0", "1", "2"]
    assert [r["resize_size"] for r in rows[1:3]] == ["24576", "36864"]

    # Per-arena active bytes include both allocators. The HPA limit applies
    # to the padded extent, including for the 64 KiB usable-size allocation.
    config.write_text("hpa:true,hpa_slab_max_alloc:65536\nhpa_sec_nshards:0\n")
    profile = bench + ["--config", config, "--coverage", coverage, "-i", "1"]
    run(profile + [replay])
    rows = read_rows(stats)
    assert [(int(r["hpa_active_bytes"]), int(r["pac_active_bytes"])) for r in rows] == [
        (45056, 0), (24576, 0), (36864, 0), (36864, 69632), (36864, 204800),
        (0, 204800), (0, 135168), (0, 0),
    ]
    assert rows[4]["active_bytes"] == "241664"
    assert (rows[-1]["hpa_alloc_count"], rows[-1]["pac_alloc_count"]) == ("1", "2")

    # A higher limit can serve both former PAC allocations. Preserve the
    # observed backend for comparison and count allocated bytes before resize.
    run(profile + ["--hpa-slab-max-alloc", "262144", replay])
    bands = {r["usize_max"]: r for r in read_rows(coverage)}
    assert bands["65536"]["alloc_count"] == "2"
    totals = bands["all"]
    assert (totals["source_hpa_count"], totals["source_hpa_bytes"]) == ("1", "45056")
    assert (totals["hpa_count"], totals["hpa_bytes"]) == ("3", "249856")
    for invalid in ("hpa_slab_max_alloc:bogus", "page_size:8192", "hugepage_size:4096",
                    "hpa_hugify_delay_ms:-1", f"hpa_min_purge_interval_ms:{2**64}",
                    f"calloc_madvise_threshold:{2**64 - 1}",
                    "experimental_hpa_sec_trim:bad", "hpa_sec_nshards:-1",
                    "disable_large_size_classes:false", "hpa_dirty_mult:2", "system_thp_mode:bogus"):
        run(profile + ["--override", invalid, replay], success=False)

    # Match production bounds and preserve the full unsigned delay range.
    maximum = 2**64 - 1
    options = (f"hpa_hugify_delay_ms:{maximum},hpa_min_purge_interval_ms:{maximum},"
               "experimental_hpa_sec_trim:true,hpa_slab_max_alloc:0,hpa_purge_threshold:0,"
               f"hpa_hugification_threshold:{maximum},hpa_sec_nshards:256,"
               "hpa_sec_max_alloc:0,experimental_pac_sec_max_bytes:0,dirty_decay_ms:-1")
    result = run(bench + ["--override", options, replay])
    for expected in (f"hpa_hugify_delay_ms:{maximum}", f"hpa_min_purge_interval_ms:{maximum}",
                     "experimental_hpa_sec_trim:true", "hpa_slab_max_alloc:4096",
                     f"hpa_hugification_threshold:{hugepage_size}", "hpa_purge_threshold:4096",
                     "hpa_sec_nshards:255", "hpa_sec_max_alloc:4096",
                     "experimental_pac_sec_max_bytes:262144", "dirty_decay_ms:-1"):
        assert expected in result.stdout, result.stdout

    # Alignment, zeroing, and guards each independently require the PAC.
    raw.write_text(header +
                   "0,4096,1,pa_alloc,45056,40960,0,64,0,0,1,1\n"
                   "0,65536,2,pa_alloc,45056,40960,0,8192,0,0,0,1\n"
                   "0,131072,3,pa_alloc,45056,40960,0,64,1,0,0,1\n"
                   "0,196608,4,pa_alloc,45056,40960,0,64,0,1,0,1\n")
    run(preprocess)
    rows = read_rows(replay)
    assert [(r["alignment"], r["zero"], r["guarded"], r["pai"]) for r in rows] == [
        ("64", "0", "0", "1"), ("8192", "0", "0", "0"),
        ("64", "1", "0", "0"), ("64", "0", "1", "0"),
    ]
    # Changing the threshold must leave recorded PA zero flags intact.
    for threshold in (0, 65536):
        run(bench_no_hpa_sec + ["--override",
                                f"calloc_madvise_threshold:{threshold}", replay])
        row = read_rows(stats)[-1]
        assert (row["hpa_alloc_count"], row["pac_alloc_count"]) == ("1", "3")
    run(bench + ["--override", "hpa:false", replay])
    assert read_rows(stats)[-1]["pac_alloc_count"] == "4"

    # The same cached extent can serve two slabs in different size bands.
    # Use arena 5's affinity in each set, even when the address is reused.
    raw.write_text(header +
                   "5,4096,1,pa_alloc,28672,112,1,4096,0,0,1,1\n"
                   "5,4096,2,pa_dalloc,28672,,1,0,0,0,1,1\n"
                   "5,4096,3,pa_alloc,28672,7168,1,4096,0,0,1,1\n"
                   "5,4096,4,pa_dalloc,28672,,1,0,0,0,1,1\n")
    run(preprocess)
    run(bench + ["--shard-sets", "2|3", replay],
        conf="background_thread:false,narenas:8")
    rows = read_rows(stats)
    assert [(r["set_id"], r["shard_id"], r["alloc_count"]) for r in rows] == [
        ("0", "1", "1"), ("1", "2", "1"),
    ]

    # The first request creates a set shard but falls back to PAC for
    # alignment. JET's default extent hooks need the right nonzero arena.
    raw.write_text(header +
                   "5,65536,1,pa_alloc,45056,40960,0,8192,0,0,0,1\n"
                   "5,131072,2,pa_alloc,28672,112,1,4096,0,0,1,1\n")
    run(preprocess)
    config.write_text("narenas:8,hpa_shard_sets:true,hpa_shard_sets_nshards:2|3\n"
                      "dirty_decay_ms:10,muzzy_decay_ms:0\n")
    run(bench_no_hpa_sec + ["--config", config, replay], conf="narenas:1")
    rows = read_rows(stats)
    assert [(r["set_id"], r["shard_id"], r["active_bytes"]) for r in rows] == [
        ("-2", "5", "45056"), ("0", "1", "28672"), ("1", "2", "0"),
    ], rows
    run(bench + ["--config", config, "--override", "narenas:4", replay])
    assert read_rows(stats)[-1]["set_id"] == "-1"  # Manual arena.
    run(bench + ["--coverage", stats, replay], success=False)

    # With -n, even the highest folded arena is automatic.
    raw.write_text(header + "7,4096,1,pa_alloc,28672,112,1,4096,0,0,1,1\n")
    run(preprocess)
    for count in (2, 8):
        config.write_text(f"narenas:{count}\n")
        result = run(bench + ["--config", config, "--shard-sets", "2|3", "-n", "4", replay])
        assert "narenas:4," in result.stdout
        assert [(r["set_id"], r["shard_id"]) for r in read_rows(stats)] == [("0", "1")]

    # Require the collector's full header and fields on every event.
    alloc = "0,4096,1,pa_alloc,45056,40960,0,64,0,0,0,1\n"
    raw.write_text(header + "0,4096,1\n")
    assert "Missing fields" in run(preprocess, success=False).stderr
    no_tid = header.replace(",tid", "") + alloc.rsplit(",", 1)[0] + "\n"
    for bad in (no_tid,
                header + alloc.rsplit(",", 1)[0],
                header + alloc.replace(",40960,", ",,"),
                header + alloc.replace("pa_alloc", "hpa_alloc"),
                header + alloc.rstrip() + ",0\n"):
        raw.write_text(bad)
        run(preprocess, success=False)
    for args in ("3,0,0,1", "64,2,0,1", "64,0,0,2"):
        raw.write_text(header + f"0,4096,1,pa_alloc,45056,40960,0,{args},1\n")
        run(preprocess, success=False)

    # A late failure must not publish a valid-looking replay prefix.
    previous = replay.read_bytes()
    raw.write_text(header + alloc + alloc)
    run(preprocess, success=False)
    assert replay.read_bytes() == previous
    missing = root / "missing.csv"
    run(preprocess[:-1] + [missing], success=False)
    assert not missing.exists() and not list(root.glob("missing.csv.*"))

    # Free and resize carry flags but leave usize to the live allocation.
    raw.write_text(header + alloc +
                   "0,4096,2,pa_shrink,24576,,0,0,0,0,0,1\n"
                   "0,4096,3,pa_expand,36864,,0,0,1,0,0,2\n"
                   "0,4096,4,pa_dalloc,36864,,0,0,0,0,0,3\n"
                   "0,4096,5,pa_alloc,28672,112,1,4096,0,0,1,1\n"
                   "0,4096,6,pa_dalloc,28672,,1,0,0,0,1,2\n")
    run(preprocess)
    rows = read_rows(replay)
    assert [r["usize"] for r in rows] == ["40960", "20480", "32768", "32768", "112", "112"]
    assert (rows[2]["zero"], rows[2]["tid"]) == ("1", "2")
    assert (rows[-1]["is_frequent"], rows[-1]["pai"]) == ("1", "1")
    # HPA cannot expand in place with zeroing. Only the replacement
    # compares its usable size (excluding padding) with the threshold.
    for threshold, expected in [(None, ("36864", "0")), (32769, ("36864", "0")),
                                (32768, ("0", "36864"))]:
        opts = [] if threshold is None else [
            "--override", f"calloc_madvise_threshold:{threshold}"]
        run(bench_no_hpa_sec + ["-i", "1", *opts, replay])
        move = read_rows(stats)[2]
        assert move["resize_moves"] == "1"
        assert (move["hpa_active_bytes"], move["pac_active_bytes"]) == expected

    # The second extent blocks growth. Even at threshold zero, the
    # replacement for a nonzeroing expansion remains eligible for HPA.
    raw.write_text(header + alloc +
                   "0,131072,2,pa_alloc,45056,40960,0,64,0,0,0,1\n"
                   "0,4096,3,pa_expand,53248,,0,0,0,0,0,1\n")
    run(preprocess)
    run(bench_no_hpa_sec + ["--override", "calloc_madvise_threshold:0", replay])
    move = read_rows(stats)[-1]
    assert (move["resize_moves"], move["hpa_active_bytes"], move["pac_active_bytes"]) == (
        "1", "98304", "0")

    for bad in ("1,4096,2,pa_dalloc,45056,,0,0,0,0,0,1",  # Wrong arena.
                "0,4096,2,pa_dalloc,24576,,0,0,0,0,0,1",  # Missed shrink.
                "0,4096,2,pa_shrink,4096,,0,0,0,0,0,1",   # Only padding.
                "0,4096,2,pa_expand,24576,,0,0,0,0,0,1",  # Wrong direction.
                "0,4096,2,pa_shrink,24576,,0,0,0,0,1,1",  # Wrong PAI.
                "0,4096,2,pa_dalloc,45056,,1,0,0,0,0,1",  # Wrong slab bit.
                "0,4096,2,pa_dalloc,45056,,0,0,0,1,0,1",  # Wrong guard bit.
                "0,4096,2,pa_dalloc,45056,,,0,0,,,1",  # Missing flags.
                "0,4096,2,pa_dalloc,45056,40960,0,0,0,0,0,1"):  # Extra usize.
        raw.write_text(header + alloc + bad + "\n")
        run(preprocess, success=False)

    # Equal timestamps can reverse a resize, free and reuse across CPUs.
    reuse = "1,4096,2,pa_alloc,28672,112,1,4096,0,0,1,3\n"
    free = "0,4096,2,pa_dalloc,24576,,0,0,0,0,0,2\n"
    shrink = "0,4096,2,pa_shrink,24576,,0,0,0,0,0,1\n"
    raw.write_text(header + alloc + reuse + free + shrink)
    run(preprocess)
    rows = read_rows(replay)
    assert [(r["operation"], r["tid"]) for r in rows] == [
        ("0", "1"), ("2", "1"), ("1", "2"), ("0", "3")]
    run(bench + [replay])

    # A free can match the original size even with two resizes pending.
    free_original = "0,4096,2,pa_dalloc,45056,,0,0,0,0,0,2\n"
    expand = "0,4096,2,pa_expand,45056,,0,0,0,0,0,1\n"
    raw.write_text(header + alloc + free_original + shrink + expand)
    run(preprocess)
    assert [r["operation"] for r in read_rows(replay)] == ["0", "2", "2", "1"]

    # Two resizes delivered before their allocation must both survive.
    same_tick = "0,4096,2,pa_alloc,45056,40960,0,64,0,0,0,2\n"
    raw.write_text(header + shrink + expand + same_tick + free_original)
    run(preprocess)
    assert [r["operation"] for r in read_rows(replay)] == ["0", "2", "2", "1"]

    # Reverse delivery of consecutive shrinks and then consecutive grows.
    raw.write_text(header + alloc + shrink +
                   "0,4096,2,pa_shrink,36864,,0,0,0,0,0,2\n"
                   "0,4096,3,pa_expand,45056,,0,0,0,0,0,1\n"
                   "0,4096,3,pa_expand,36864,,0,0,0,0,0,2\n"
                   "0,4096,4,pa_dalloc,45056,,0,0,0,0,0,1\n")
    run(preprocess)
    assert [r["resize_size"] for r in read_rows(replay)[1:-1]] == [
        "36864", "24576", "36864", "45056"]
    run(bench_no_hpa_sec + [replay])

    # A single shrink after reuse must refer to the second allocation.
    realloc = "0,4096,2,pa_alloc,45056,40960,0,64,0,0,0,1\n"
    for events in (free_original + realloc + shrink, realloc + shrink + free_original,
                   realloc + free_original + shrink):
        raw.write_text(header + alloc + events)
        run(preprocess)
        rows = read_rows(replay)
        assert [r["operation"] for r in rows] == ["0", "1", "0", "2"]
        assert rows[-1]["size_or_alloc_index"] == "1"

    # The original allocation can predate capture, even with same-tick reuse.
    for new_alloc in (realloc, reuse):
        raw.write_text(header + free_original + new_alloc)
        assert "Unmatched frees: 1" in run(preprocess).stdout
        assert [r["operation"] for r in read_rows(replay)] == ["0"]

    # When multiple resizes and reuse coincide, keep their file order.
    raw.write_text(header + alloc + shrink + expand + free_original + reuse)
    run(preprocess)
    assert [r["operation"] for r in read_rows(replay)] == ["0", "2", "2", "1", "0"]

    # Sorting both shrinks by size would move the second one before reuse.
    raw.write_text(header + alloc + shrink + free + realloc +
                   "0,4096,2,pa_shrink,36864,,0,0,0,0,0,2\n")
    run(preprocess)
    assert [(r["size_or_alloc_index"], r["resize_size"]) for r in read_rows(replay)
            if r["operation"] == "2"] == [("0", "24576"), ("1", "36864")]

    raw.write_text(header + alloc + reuse + reuse)
    assert "Duplicate live allocation" in run(preprocess, success=False).stderr
    raw.write_text(header + free + shrink + "1,8192,3,pa_alloc,28672,112,1,4096,0,0,1,3\n")
    result = run(preprocess)
    assert "Unmatched frees: 1" in result.stdout and "Unmatched resizes: 1" in result.stdout

    # Same workload, different uptime and sampling density. There must be
    # exactly one final snapshot even if the last event is a sample.
    snapshots = []
    for offset in (0, 10**14, 2**64 - 4):
        raw.write_text(header +
                       f"0,4096,{offset},pa_alloc,45056,40960,0,64,0,0,1,3\n"
                       f"0,4096,{offset+1},pa_dalloc,45056,,0,0,0,0,1,4\n"
                       f"0,65536,{offset+2},pa_alloc,69632,65536,0,64,0,0,0,3\n"
                       f"0,65536,{offset+3},pa_dalloc,69632,,0,0,0,0,0,4\n")
        run(preprocess)
        for interval in ("1", "0"):
            result = run(bench_no_hpa_sec + ["-i", interval, replay])
            assert "hpa_slab_max_alloc:65536" in result.stdout
            rows = read_rows(stats)
            assert len(rows) == (4 if interval == "1" else 1)
            snapshots.append(rows[-1])
    assert all(row == snapshots[0] for row in snapshots)
    assert snapshots[0]["elapsed_ns"] == "3"
    assert snapshots[0]["dirty_bytes"] == "45056"
    assert int(snapshots[0]["pac_dirty_bytes"]) >= 69632
    assert snapshots[0]["hpa_sec_bytes"] == "0"
    if "#define JEMALLOC_STATS" not in defs:
        assert snapshots[0]["empty_pageslabs_total"] == ""
    else:
        assert snapshots[0]["empty_pageslabs_total"] == "1"
    for opt, dirty in [("always", hugepage_size), ("madvise", 45056)]:
        run(bench_no_hpa_sec + ["--override", "system_thp_mode:" + opt, replay])
        assert int(read_rows(stats)[-1]["dirty_bytes"]) == dirty
    run(bench_no_hpa_sec + ["--override", "system_thp_mode:always,"
                            "experimental_hpa_start_huge_if_thp_always:false", replay])
    assert read_rows(stats)[-1]["dirty_bytes"] == "45056"
    for conf in ("timer_scale:2", "lg_extent_max_active_fit:4"):
        result = run(bench + [replay], success=False, conf=conf)
        assert "Replay needs " + conf_name in result.stderr

    # Two freeing threads can retain more than a single SEC bin's limit.
    allocs = [f"0,{65536*i},{i},pa_alloc,28672,112,1,4096,0,0,1,1" for i in range(1, 17)]
    frees = [f"0,{65536*i},{16+i},pa_dalloc,28672,,1,0,0,0,1,{1+i%2}"
             for i in range(1, 17)]
    raw.write_text(header + "\n".join(allocs + frees) + "\n")
    run(preprocess)
    assert [r["tid"] for r in read_rows(replay)[-2:]] == ["2", "1"]
    for backend, setting in [("hpa", "hpa_sec_nshards:"),
                             ("pac", "hpa:false,experimental_pac_sec_nshards:")]:
        for n in (1, 2):
            run(bench + ["--override", setting + str(n), replay])
            row = read_rows(stats)[-1]
            assert int(row[backend + "_sec_bytes"]) == 8 * n * 28672
            assert row["active_bytes"] == "0"
            assert int(row[backend + "_sec_misses"]) > 0
            assert int(row[backend + "_sec_dalloc_flush"]) == (2 if n == 1 else 0)

    # One cold request followed by a hit on the same SEC shard.
    raw.write_text(header + "".join(
        f"0,4096,{i},pa_alloc,28672,112,1,4096,0,0,1,1\n"
        f"0,4096,{i+1},pa_dalloc,28672,,1,0,0,0,1,1\n"
        for i in (1, 3)))
    run(preprocess)
    pac = bench + ["--override", "hpa:false,experimental_pac_sec_nshards:1"]
    for backend, command in [("hpa", bench), ("pac", pac)]:
        run(command + [replay])
        row = read_rows(stats)[-1]
        assert [row[backend + "_sec_" + key] for key in
                ("hits", "misses", "dalloc_flush", "overfills")] == ["1", "1", "0", "0"]

    # Keep placement repeatable when a PAC arena handles both oversized
    # alignment and guards. Each expansion refers to the original index.
    raw.write_text(header + "".join(
        f"0,{i * 16777216},{4*i},pa_alloc,45056,40960,0,16777216,0,0,0,1\n"
        f"0,{i * 16777216 + 131072},{4*i+1},pa_alloc,28672,112,1,4096,0,1,0,1\n"
        f"0,{i * 16777216},{4*i+2},pa_expand,69632,,0,0,0,0,0,1\n"
        f"0,{i * 16777216},{4*i+3},pa_dalloc,69632,,0,0,0,0,0,2\n"
        for i in range(1, 25)))
    run(preprocess)
    run(bench + ["-i", "1", replay])
    first = stats.read_bytes()
    run(bench + ["-i", "1", replay])
    assert stats.read_bytes() == first
    assert int(read_rows(stats)[-1]["pac_active_bytes"]) == 24 * 28672

    # The replay limit forces the expansion to move to PAC. The original
    # allocation index remains valid through the next shrink and free.
    raw.write_text(header +
                   "0,4096,1,pa_alloc,45056,40960,0,64,0,0,0,1\n"
                   "0,4096,2,pa_expand,69632,,0,0,0,0,0,2\n"
                   "0,4096,3,pa_shrink,24576,,0,0,0,0,0,2\n"
                   "0,4096,4,pa_dalloc,24576,,0,0,0,0,0,3\n")
    run(preprocess)
    result = run(bench_no_hpa_sec + ["--shard-sets", "1", "--coverage", coverage,
                                     "-i", "1", replay])
    assert "Resize moves: 1" in result.stdout
    assert read_rows(coverage)[-1]["alloc_count"] == "1"
    rows = read_rows(stats)
    assert [sum(int(r["active_bytes"]) for r in rows if int(r["operation_count"]) == i)
            for i in range(1, 5)] == [45056, 69632, 24576, 0]
    final = [r for r in rows if r["operation_count"] == "4"]
    assert [(r["set_id"], r["resize_moves"], r["alloc_count"], r["dealloc_count"])
            for r in final] == [("-2", "1", "1", "1"), ("0", "0", "1", "1")]
    result = run(bench_no_hpa_sec + ["--hpa-slab-max-alloc", "131072", replay])
    assert "Resize moves: 0" in result.stdout

    # Remapping must not mask a reference to the wrong original arena.
    valid = replay.read_text()
    no_tid = "\n".join(line.rsplit(",", 1)[0] for line in valid.splitlines()) + "\n"
    for bad in (no_tid, valid.rsplit(",", 1)[0],
                valid.replace(",usize,", ",wrong,"),
                valid.replace("45056,1,0,40960", "45056,1,2,40960"),
                valid.replace("0,1,0,4,", "1,1,0,4,"),
                valid.replace("0,1,0,4,", f"0,1,0,{2**64 - 1},"),
                valid.replace("0,1,0,4,", f"0,1,0,{2**64},"),
                valid.replace("45056,1,0,40960,0,64,0,0", "8192,1,0,4096,0,64,0,1"),
                valid.replace("45056,1,0,40960", "45056,1,0,32768"),
                valid.replace("20480,0,0,0,0,0,3", "20480,0,0,0,0,1,3")):
        assert bad != valid
        replay.write_text(bad)
        run(bench + ["-n", "1", replay], success=False)
    replay.write_text(valid)
    alias = root / "alias"
    alias.symlink_to(replay)
    run([tools / "pa_microbench", "-o", alias, replay], success=False)
    assert replay.read_text() == valid
    run([tools / "pa_microbench", "--config", config, "-o", config, replay], success=False)

    # A bad final free fails after several snapshots. Never publish a
    # partial result or disturb the outputs from an earlier replay.
    outputs = bench + ["-i", "1", "--coverage", coverage, replay]
    stats.write_text("old stats")
    coverage.write_text("old coverage")
    link = root / "link"
    link.symlink_to(coverage)
    for invalid in (root, "", link):
        run(bench + ["--coverage", invalid, replay], success=False)
        assert stats.read_text() == "old stats"
    assert link.is_symlink() and coverage.read_text() == "old coverage"
    missing_parent = root / "absent" / stats.name
    failure = run(bench + ["--coverage", missing_parent, replay], success=False)
    assert str(missing_parent) in failure.stderr
    coverage.chmod(0o444)
    if not os.access(coverage, os.W_OK):
        run(outputs, success=False)
        assert stats.read_text() == "old stats" and coverage.read_text() == "old coverage"
    coverage.chmod(0o600)
    replay.write_text(valid.replace("0,1,0,4,", "0,1,1,4,"))
    assert "Invalid allocation reference" in run(outputs, success=False).stderr
    assert stats.read_text() == "old stats" and coverage.read_text() == "old coverage"
    stats.unlink()
    coverage.unlink()
    run(outputs, success=False)
    assert not stats.exists() and not coverage.exists()
    assert not list(root.glob("stats.csv.*")) and not list(root.glob("coverage.csv.*"))
    replay.write_text(valid)
    run(bench + ["--coverage", f"{root}/./stats.csv", replay], success=False)
    assert not stats.exists()
    mask = os.umask(0o027)
    try:
        run(outputs)
    finally:
        os.umask(mask)
    for path in (stats, coverage):
        assert path.stat().st_mode & 0o777 == 0o640
        path.chmod(0o600)
    run(outputs)
    assert all(path.stat().st_mode & 0o777 == 0o600 for path in (stats, coverage))

    # Sets route by region size for slabs. Requests above the sets use PAC.
    raw.write_text(header + "0,4096,1,pa_alloc,28672,112,1,4096,0,0,1,1\n"
                   "0,1048576,2,pa_alloc,45056,40960,0,64,0,0,1,1\n"
                   "0,2097152,3,pa_alloc,135168,131072,0,64,0,0,0,1\n")
    run(preprocess)
    sets = bench_no_hpa_sec + ["--shard-sets", "1|0|0|1", "-i", "0", replay]
    run(sets)
    rows = [(r["set_id"], r["active_bytes"]) for r in read_rows(stats)]
    assert rows == [("-2", "135168"), ("0", "28672"), ("1", "45056")], rows
    run(sets, success=False, conf="background_thread:false,hpa:true")
print("PA trace tests passed")
