#include "test/jemalloc_test.h"

#include "jemalloc/internal/hpa.h"
#include "jemalloc/internal/hpa_shard_set.h"
#include "jemalloc/internal/san.h"

/*
 * Every config sets all options that tell the modes apart, and is skipped
 * unless they took effect, since a later option source can override them.
 */
#define MODE(hpa, sets, hpa_sec, pac_sec, guard_small, guard_large)            \
	"hpa:" #hpa ",hpa_shard_sets:" #sets ",hpa_sec_nshards:" #hpa_sec      \
	",experimental_pac_sec_nshards:" #pac_sec                              \
	",san_guard_small:" #guard_small ",san_guard_large:" #guard_large
/* No background purging between reads; HPA purges whenever asked. */
#define COMMON "background_thread:false,hpa_min_purge_interval_ms:0,"

static test_status_t run(void);

static const test_config_t configs[] = {
    {"pac", COMMON MODE(false, false, 0, 0, 0, 0), NULL, run},
    {"pac_sec", COMMON MODE(false, false, 0, 2, 0, 0), NULL, run},
    {"san_guard", COMMON MODE(false, false, 0, 0, 1, 1), NULL, run},
    {"hpa", COMMON MODE(true, false, 2, 0, 0, 0), hpa_supported, run},
    {"hpa_no_sec", COMMON MODE(true, false, 0, 0, 0, 0), hpa_supported, run},
    {"hpa_shard_sets",
        COMMON MODE(true, true, 2, 0, 0, 0) ",hpa_shard_sets_nshards:2|0|3",
        hpa_supported, run},
};

#define MERGED "stats.arenas." STRINGIFY(MALLCTL_ARENAS_ALL) "."

static size_t
get(const char *name) {
	size_t value = 0, sz = sizeof(value);
	expect_d_eq(mallctl(name, &value, &sz, NULL, 0), 0, "%s", name);
	return value;
}

static uint64_t
get_u64(const char *name) {
	uint64_t value = 0;
	size_t   sz = sizeof(value);
	expect_d_eq(mallctl(name, &value, &sz, NULL, 0), 0, "%s", name);
	return value;
}

static size_t
get_j(const char *fmt, unsigned j) {
	char name[128];
	malloc_snprintf(name, sizeof(name), fmt, j);
	return get(name);
}

static size_t
sum(const char *fmt, unsigned n) {
	size_t total = 0;
	for (unsigned j = 0; j < n; j++) {
		total += get_j(fmt, j);
	}
	return total;
}

/* Whether the active config's mode options took effect. */
static bool
mode_applied(void) {
	char mode[256];
	malloc_snprintf(mode, sizeof(mode),
	    "hpa:%s,hpa_shard_sets:%s,hpa_sec_nshards:%zu,"
	    "experimental_pac_sec_nshards:%zu,san_guard_small:%zu,"
	    "san_guard_large:%zu",
	    opt_hpa ? "true" : "false", opt_hpa_shard_sets ? "true" : "false",
	    opt_hpa_sec_opts.nshards, opt_pac_sec_opts.nshards,
	    opt_san_guard_small, opt_san_guard_large);
	for (unsigned i = 0; i < ARRAY_SIZE(configs); i++) {
		if (strcmp(configs[i].name, test_config_name()) == 0) {
			return strstr(configs[i].malloc_conf, mode) != NULL;
		}
	}
	return false;
}

/*
 * Checks the invariants among the stats, and that since the previous call
 * resident dropped by no more than was purged, and mapped + retained did not
 * drop if retaining.
 */
static void
check_stats(void) {
	static size_t prev_resident_purged, prev_vm;
	uint64_t      epoch = 1;
	expect_d_eq(mallctl("epoch", NULL, NULL, &epoch, sizeof(epoch)), 0,
	    "Unexpected epoch failure");
	size_t active = get("stats.active");
	size_t resident = get("stats.resident");
	size_t mapped = get("stats.mapped");
	size_t dirty = get(MERGED "pdirty") * PAGE;

	expect_zu_le(get("stats.allocated"), active, "allocated > active");
	expect_zu_le(active + dirty, resident, "active + dirty > resident");
	expect_zu_le(resident, mapped, "resident > mapped");
	/* Sampled small objects are promoted to large extents. */
	if (!opt_prof) {
		size_t slabs = 0;
		for (unsigned j = 0; j < SC_NBINS; j++) {
			slabs += get_j("arenas.bin.%u.slab_size", j)
			    * get_j(MERGED "bins.%u.curslabs", j);
		}
		expect_zu_eq(active,
		    slabs + get(MERGED "large.allocated")
		        + sum(MERGED "lextents.%u.curlextents",
		              SC_NSIZES - SC_NBINS)
		            * sz_large_pad,
		    "active != slabs + large extents");
	}
	expect_zu_eq(dirty,
	    sum(MERGED "extents.%u.dirty_bytes", SC_NPSIZES)
	        + get(MERGED "hpa_shard.ndirty") * PAGE
	        + get(MERGED "hpa_sec_bytes"),
	    "dirty != PAC dirty + HPA dirty + HPA SEC");

	/* Muzzy pages are not resident; both purge counters are in pages. */
	size_t resident_purged = resident
	    + (size_t)(get_u64(MERGED "dirty_purged")
	          + get_u64(MERGED "hpa_shard.npurges"))
	        * PAGE;
	expect_zu_ge(resident_purged, prev_resident_purged,
	    "resident dropped by more than was purged");
	prev_resident_purged = resident_purged;
	size_t vm = mapped + get("stats.retained");
	expect_true(
	    vm >= prev_vm || !opt_retain, "mapped + retained decreased");
	prev_vm = vm;
}

TEST_BEGIN(test_stats_sanity) {
	test_skip_if(!config_stats);
	test_skip_if(!mode_applied() || background_thread_enabled());

	const size_t sizes[] = {64, PAGE, 5 * PAGE, 10 * PAGE};
	void        *ptrs[2048];
	for (unsigned i = 0; i < ARRAY_SIZE(ptrs); i++) {
		ptrs[i] = mallocx(sizes[i % ARRAY_SIZE(sizes)], 0);
		expect_ptr_not_null(ptrs[i], "Unexpected mallocx() failure");
	}
	check_stats();
	for (unsigned i = 0; i < ARRAY_SIZE(ptrs); i += 2) {
		dallocx(ptrs[i], 0);
	}
	mallctl("thread.tcache.flush", NULL, NULL, NULL, 0);
	check_stats();
	expect_d_eq(mallctl("arena." STRINGIFY(MALLCTL_ARENAS_ALL) ".purge",
	                NULL, NULL, NULL, 0),
	    0, "Unexpected purge failure");
	check_stats();
	for (unsigned i = 1; i < ARRAY_SIZE(ptrs); i += 2) {
		dallocx(ptrs[i], 0);
	}
	check_stats();
}
TEST_END

static test_status_t
run(void) {
	return test_no_reentrancy(test_stats_sanity);
}

int
main(void) {
	return test_configs(configs, ARRAY_SIZE(configs));
}
