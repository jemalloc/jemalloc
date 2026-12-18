#!/usr/bin/env python3
"""Check PA trace preprocessing and replay using the given build directory."""
import csv
import os
from pathlib import Path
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
env = dict(os.environ, MALLOC_CONF="hpa:false,background_thread:false,cache_oblivious:true",
           MALLOC_CONF_TEST="")
header = "arena_ind,addr,nsecs,probe,size,usize,is_frequent\n"
pa_header = header.rstrip() + ",alignment,zero,guarded,pai\n"
tid_header = pa_header.rstrip() + ",tid\n"


def run(command, success=True, conf=None):
    run_env = env if conf is None else dict(env, MALLOC_CONF=env["MALLOC_CONF"] + "," + conf)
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
    preprocess = [tools / "pa_data_preprocessor", "pa", raw, replay]
    bench = [tools / "pa_microbench", "-o", stats]
    run([tools / "pa_microbench", "--help"], conf="hpa:true")
    run([tools / "pa_microbench", "--config"], success=False)

    # A failed request has no extent and must not consume an allocation index.
    raw.write_text(pa_header +
                   "0,0,1,pa_alloc_err,45056,40960,0,64,0,0,2\n"
                   "0,4096,2,pa_alloc,45056,40960,0,64,0,0,1\n"
                   "0,4096,3,pa_shrink,24576,20480,0,0,0,0,1\n"
                   "0,4096,4,pa_expand,36864,32768,0,0,0,0,1\n"
                   "0,1048576,5,pa_alloc,69632,65536,0,64,0,0,0\n"
                   "0,2097152,6,pa_alloc,135168,131072,0,64,0,0,0\n"
                   "0,4096,7,pa_dalloc,36864,32768,0,0,0,0,1\n"
                   "0,1048576,8,pa_dalloc,69632,65536,0,0,0,0,0\n"
                   "0,2097152,9,pa_dalloc,135168,131072,0,0,0,0,0\n")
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
    profile = bench + ["-p", "--config", config, "--coverage", coverage, "-i", "1"]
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
                    "disable_large_size_classes:false", "hpa_dirty_mult:2", "system_thp_mode:bogus"):
        run(profile + ["--override", invalid, replay], success=False)

    # Alignment, zeroing, and guards each independently require the PAC.
    raw.write_text(pa_header +
                   "0,4096,1,pa_alloc,45056,40960,0,64,0,0,1\n"
                   "0,65536,2,pa_alloc,45056,40960,0,8192,0,0,0\n"
                   "0,131072,3,pa_alloc,45056,40960,0,64,1,0,0\n"
                   "0,196608,4,pa_alloc,45056,40960,0,64,0,1,0\n")
    run(preprocess)
    rows = read_rows(replay)
    assert [(r["alignment"], r["zero"], r["guarded"], r["pai"]) for r in rows] == [
        ("64", "0", "0", "1"), ("8192", "0", "0", "0"),
        ("64", "1", "0", "0"), ("64", "0", "1", "0"),
    ]
    run(bench + ["-p", replay])
    row = read_rows(stats)[-1]
    assert (row["hpa_alloc_count"], row["pac_alloc_count"]) == ("1", "3")
    run(bench + ["-p", "--override", "hpa:false", replay])
    assert read_rows(stats)[-1]["pac_alloc_count"] == "4"

    # The same cached extent can serve two slabs in different size bands.
    # Use arena 5's affinity in each set, even when the address is reused.
    raw.write_text(pa_header +
                   "5,4096,1,pa_alloc,28672,112,1,4096,0,0,1\n"
                   "5,4096,2,pa_dalloc,28672,112,1,0,0,0,1\n"
                   "5,4096,3,pa_alloc,28672,7168,1,4096,0,0,1\n"
                   "5,4096,4,pa_dalloc,28672,7168,1,0,0,0,1\n")
    run(preprocess)
    run(bench + ["-s", "--shard-sets", "2|3", replay],
        conf="background_thread:false,narenas:8")
    rows = read_rows(stats)
    assert [(r["set_id"], r["shard_id"], r["alloc_count"]) for r in rows] == [
        ("0", "1", "1"), ("1", "2", "1"),
    ]

    # The first request creates a set shard but falls back to PAC for
    # alignment. JET's default extent hooks need the right nonzero arena.
    raw.write_text(pa_header +
                   "5,65536,1,pa_alloc,45056,40960,0,8192,0,0,0\n"
                   "5,131072,2,pa_alloc,28672,112,1,4096,0,0,1\n")
    run(preprocess)
    config.write_text("narenas:8,hpa_shard_sets:true,hpa_shard_sets_nshards:2|3\n"
                      "dirty_decay_ms:10,muzzy_decay_ms:0\n")
    run(bench + ["--config", config, "-p", replay], conf="narenas:1")
    rows = read_rows(stats)
    assert [(r["set_id"], r["shard_id"], r["active_bytes"]) for r in rows] == [
        ("-2", "5", "45056"), ("0", "1", "28672"), ("1", "2", "0"),
    ], rows
    run(bench + ["--config", config, "--override", "narenas:4", replay])
    assert read_rows(stats)[-1]["set_id"] == "-1"  # Manual arena.
    run(bench + ["--coverage", stats, replay], success=False)

    # Reject invalid request fields and changes of backend within one lifetime.
    for args in ("3,0,0,1", "64,2,0,1", "64,0,0,2",
                 "64,0,0,1\n0,4096,2,pa_dalloc,45056,40960,0,0,0,0,0"):
        raw.write_text(pa_header + f"0,4096,1,pa_alloc,45056,40960,0,{args}\n")
        run(preprocess, success=False)

    # A late failure must not publish a valid-looking replay prefix.
    previous = replay.read_bytes()
    raw.write_text(pa_header + "0,4096,1,pa_alloc,45056,40960,0,64,0,0,1\n"
                   "0,4096,2,pa_alloc,45056,40960,0,64,0,0,1\n")
    run(preprocess, success=False)
    assert replay.read_bytes() == previous
    missing = root / "missing.csv"
    run(preprocess[:-1] + [missing], success=False)
    assert not missing.exists() and not list(root.glob("missing.csv.*"))

    # Same workload, different uptime and sampling density. There must be
    # exactly one final snapshot even if the last event is a sample.
    snapshots = []
    for offset in (0, 10**14, 2**64 - 4):
        raw.write_text(tid_header +
                       f"0,4096,{offset},pa_alloc,45056,40960,0,64,0,0,1,3\n"
                       f"0,4096,{offset+1},pa_dalloc,45056,40960,0,0,0,0,1,4\n"
                       f"0,65536,{offset+2},pa_alloc,69632,65536,0,64,0,0,0,3\n"
                       f"0,65536,{offset+3},pa_dalloc,69632,65536,0,0,0,0,0,4\n")
        run(preprocess)
        for interval in ("1", "0"):
            result = run(bench + ["-p", "-i", interval, replay])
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
        run(bench + ["-p", "--override", "system_thp_mode:" + opt, replay])
        assert int(read_rows(stats)[-1]["dirty_bytes"]) == dirty
    run(bench + ["-p", "--override", "system_thp_mode:always,"
                 "experimental_hpa_start_huge_if_thp_always:false", replay])
    assert read_rows(stats)[-1]["dirty_bytes"] == "45056"
    for conf in ("timer_scale:2", "lg_extent_max_active_fit:4"):
        run(bench + [replay], success=False, conf=conf)

    # Two freeing threads can retain more than a single SEC bin's limit.
    allocs = [f"0,{65536*i},{i},pa_alloc,28672,112,1,4096,0,0,1,1" for i in range(1, 17)]
    frees = [f"0,{65536*i},{16+i},pa_dalloc,28672,112,1,0,0,0,1,{1+i%2}"
             for i in range(1, 17)]
    raw.write_text(tid_header + "\n".join(allocs + frees) + "\n")
    run(preprocess)
    assert [r["tid"] for r in read_rows(replay)[-2:]] == ["2", "1"]
    for backend, setting in [("hpa", "hpa_sec_nshards:"),
                             ("pac", "hpa:false,experimental_pac_sec_nshards:")]:
        for n in (1, 2):
            run(bench + ["--override", setting + str(n), replay])
            row = read_rows(stats)[-1]
            assert int(row[backend + "_sec_bytes"]) == 8 * n * 28672
            assert row["active_bytes"] == "0"

    # Keep placement repeatable when a PAC arena handles both oversized
    # alignment and guards. Each expansion refers to the original index.
    raw.write_text(tid_header + "".join(
        f"0,{i * 16777216},{4*i},pa_alloc,45056,40960,0,16777216,0,0,0,1\n"
        f"0,{i * 16777216 + 131072},{4*i+1},pa_alloc,28672,112,1,4096,0,1,0,1\n"
        f"0,{i * 16777216},{4*i+2},pa_expand,69632,65536,0,0,0,0,0,1\n"
        f"0,{i * 16777216},{4*i+3},pa_dalloc,69632,65536,0,0,0,0,0,2\n"
        for i in range(1, 25)))
    run(preprocess)
    run(bench + ["-i", "1", replay])
    first = stats.read_bytes()
    run(bench + ["-i", "1", replay])
    assert stats.read_bytes() == first
    assert int(read_rows(stats)[-1]["pac_active_bytes"]) == 24 * 28672

    # The replay limit forces the expansion to move to PAC. The original
    # allocation index remains valid through the next shrink and free.
    raw.write_text(tid_header +
                   "0,4096,1,pa_alloc,45056,40960,0,64,0,0,0,1\n"
                   "0,4096,2,pa_expand,69632,65536,0,0,0,0,0,2\n"
                   "0,4096,3,pa_shrink,24576,20480,0,0,0,0,0,2\n"
                   "0,4096,4,pa_dalloc,24576,20480,0,0,0,0,0,3\n")
    run(preprocess)
    result = run(bench + ["-p", "--shard-sets", "1", "--coverage", coverage, "-i", "1", replay])
    assert "Resize moves: 1" in result.stdout
    assert read_rows(coverage)[-1]["alloc_count"] == "1"
    rows = read_rows(stats)
    assert [sum(int(r["active_bytes"]) for r in rows if int(r["operation_count"]) == i)
            for i in range(1, 5)] == [45056, 69632, 24576, 0]
    final = [r for r in rows if r["operation_count"] == "4"]
    assert [(r["set_id"], r["resize_moves"], r["alloc_count"], r["dealloc_count"])
            for r in final] == [("-2", "1", "1", "1"), ("0", "0", "1", "1")]
    result = run(bench + ["-p", "--hpa-slab-max-alloc", "131072", replay])
    assert "Resize moves: 0" in result.stdout

    # Remapping must not mask a reference to the wrong original arena.
    valid = replay.read_text()
    for bad in (valid.replace(",usize,", ",wrong,"),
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

    # Padding is retained while a large extent shrinks and grows in place.
    raw.write_text(header + "\n".join([
        "1,8192,1,pa_hpa_resize,24576,20480,0",  # Before capture.
        "1,4096,2,pa_hpa_alloc,45056,40960,0",
        "1,4096,3,pa_hpa_resize,24576,20480,0",
        "1,4096,4,pa_hpa_resize,36864,32768,0",
        "1,4096,5,pa_hpa_dalloc,36864,32768,0",
    ]) + "\n")
    run(preprocess)
    rows = read_rows(replay)
    assert [r["operation"] for r in rows] == ["0", "2", "2", "1"]
    assert [r["size_or_alloc_index"] for r in rows[1:]] == ["0", "0", "0"]
    assert [r["usize"] for r in rows] == ["40960", "20480", "32768", "32768"]
    for mode in ("-p", "-s"):
        run(bench + [mode, "-i", "1", replay])
        active = [int(r["active_bytes"]) for r in read_rows(stats)
                  if r["shard_id"] == "1"]
        assert active == [45056, 24576, 36864, 0], active

    # Missing resize records and changes of ownership remain errors.
    for resize, free in [
        ("", "1,4096,3,pa_hpa_dalloc,24576,20480,0\n"),
        ("2,4096,3,pa_hpa_resize,24576,20480,0\n", ""),
        ("1,4096,3,pa_hpa_resize,24576,24576,0\n", ""),
    ]:
        raw.write_text(header + "1,4096,2,pa_hpa_alloc,45056,40960,0\n" + resize + free)
        run(preprocess, success=False)

    # Canonical existing probe names also work in legacy PA-format input.
    raw.write_text(header + "1,4096,1,hpa_alloc,45056,40960,0\n"
                   "1,4096,2,hpa_shrink,24576,20480,0\n"
                   "1,4096,3,hpa_dalloc,24576,20480,0\n")
    run(preprocess)
    assert [r["operation"] for r in read_rows(replay)] == ["0", "2", "1"]

    # The HPA shard index is kept, and physical SEC reuse can change usize
    # without changing the extent.
    raw.write_text("shard_ind,addr,nsecs,probe,size,usize\n"
                   "3,4096,1,hpa_alloc,4096,64\n"
                   "3,4096,2,hpa_dalloc,4096,1024\n")
    run([tools / "pa_data_preprocessor", "hpa-usize", raw, replay])
    rows = [(r["shard_ind"], r["usize"]) for r in read_rows(replay)]
    assert rows == [("3", "64"), ("3", "64")], rows
    run(bench + ["-p", replay])

    # A cached slab can be reused as a large extent before physical resize.
    raw.write_text("shard_ind,addr,nsecs,probe,size,usize\n"
                   "0,4096,1,hpa_alloc,32768,64\n"
                   "0,4096,2,hpa_expand,40960,36864\n"
                   "0,4096,3,hpa_shrink,24576,20480\n"
                   "0,4096,4,hpa_dalloc,24576,20480\n")
    run([tools / "pa_data_preprocessor", "hpa-usize", raw, replay])
    run(bench + ["-p", "-i", "1", replay])
    active = [int(r["active_bytes"]) for r in read_rows(stats)]
    assert active == [32768, 40960, 24576, 0], active

    # Shard sets route by usable size: the slab goes to the first set, whose
    # sizes its extent exceeds, and sizes above the sets fall back to the PAC,
    # which teardown empties.  The JET allocator's own HPA must stay off.
    raw.write_text("shard_ind,addr,nsecs,probe,size,usize\n"
                   "0,4096,1,hpa_alloc,28672,112\n"
                   "0,1048576,2,hpa_alloc,45056,40960\n"
                   "0,2097152,3,hpa_alloc,135168,131072\n")
    run([tools / "pa_data_preprocessor", "hpa-usize", raw, replay])
    sets = bench + ["-p", "--shard-sets", "1|0|0|1", "-i", "0", replay]
    run(sets)
    rows = [(r["set_id"], r["active_bytes"]) for r in read_rows(stats)]
    assert rows == [("-2", "135168"), ("0", "28672"), ("1", "45056")], rows
    run(sets, success=False, conf="background_thread:false,hpa:true")

    # Physical HPA rollbacks and SEC frees still pair in legacy five-column replay.
    for kind, trace in [
        ("hpa", "0,4096,1,hpa_alloc,4096\n0,4096,2,hpa_dalloc_err,4096\n"),
        ("sec", "1,1,t,1,sec_alloc,8,9,10,4096,1\n1,1,t,2,sec_dalloc,8,9,10,4096,1\n"),
    ]:
        raw.write_text("header\n" + trace)
        run([tools / "pa_data_preprocessor", kind, raw, replay])
        assert replay.read_text().splitlines()[1:] == ["0,0,4096,1,1", "0,1,0,2,1"]
        run(bench + ["-p", replay])
        run(sets, success=False)

    # Physical captures can contain unpaired cache misses, omitted frees
    # and operations that cannot be replayed without usable sizes.
    for kind, trace, ignored in [
        ("hpa", "0,4096,1,hpa_alloc,4096\n0,4096,2,hpa_expand,8192\n"
                "0,4096,3,hpa_alloc,4096\n0,4096,4,hpa_dalloc,4096\n", 1),
        ("sec", "1,1,t,0,sec_alloc,8,9,0,4096,1\n1,1,t,0,sec_alloc,8,9,,4096,1\n"
                "1,1,t,1,sec_alloc,8,9,10,4096,1\n1,1,t,2,sec_shrink,8,9,10,4096,0\n"
                "1,1,t,3,sec_alloc,8,9,10,4096,1\n1,1,t,4,sec_dalloc,8,9,10\n", 3),
    ]:
        raw.write_text("header\n" + trace)
        result = run([tools / "pa_data_preprocessor", kind, raw, replay])
        assert f"Ignored legacy events: {ignored}" in result.stdout
        assert "Replaced legacy allocations: 1" in result.stdout
        assert replay.read_text().splitlines()[1:] == [
            "0,0,4096,1,1", "0,0,4096,3,1", "0,1,1,4,1",
        ]
        run(bench + ["-p", replay])

    # An invalid record fails the replay, legacy formats included.
    replay.write_text("shard_ind,operation,size_or_alloc_index,nsecs,is_frequent\n"
                      "0,0,4096,1,1\n0,1,0,2,2\n")
    run([tools / "pa_microbench", "-p", replay], success=False)

    # Legacy PA replay files still accept four or six columns.
    replay.write_text("shard_ind,operation,size_or_alloc_index,nsecs\n"
                      "0,0,4096,1\n0,1,0,2\n")
    run(bench + ["-p", replay])
    replay.write_text("shard_ind,operation,size_or_alloc_index,nsecs,is_frequent,usize\n"
                      "0,0,45056,1,0,40960\n0,1,0,2,0,40960\n")
    run(bench + ["-p", replay])
print("PA trace tests passed")
