#include "test/jemalloc_test.h"

#include "jemalloc/internal/hpa.h"

#ifndef _WIN32
#	include <sys/wait.h>
#endif

/*
 * Sanity checks on the top-level stats, run in a process of its own for each
 * configuration below.  Add the options of a new feature here to cover it.
 */
static const struct {
	const char *conf;
	bool        hpa;
} configs[] = {
    {"", false},
    {"experimental_pac_sec_nshards:2", false},
    {"hpa:true", true},
    {"hpa:true,hpa_sec_nshards:0", true},
    {"hpa:true,hpa_shard_sets:true,hpa_shard_sets_nshards:2|0|3", true},
};

#define MERGED "stats.arenas." STRINGIFY(MALLCTL_ARENAS_ALL) "."

static char *argv0;
static bool  child;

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

static void
run_child(void) {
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

static void
run_configs(void) {
#ifndef _WIN32
	for (unsigned i = 0; i < ARRAY_SIZE(configs); i++) {
		if (configs[i].hpa && !hpa_supported()) {
			continue;
		}
		/* No background purging between reads; immediate HPA purges. */
		char conf[256];
		malloc_snprintf(conf, sizeof(conf),
		    "background_thread:false,hpa_min_purge_interval_ms:0%s%s",
		    *configs[i].conf == '\0' ? "" : ",", configs[i].conf);
		char *args[] = {argv0, "--child", conf, NULL};
		pid_t pid = fork();
		assert_d_ne(pid, -1, "Unexpected fork() failure");
		if (pid == 0) {
			execv(argv0, args);
			_exit(127);
		}
		int status;
		assert_d_eq(waitpid(pid, &status, 0), pid, "waitpid() failed");
		expect_true(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		    "Stats sanity failed with \"%s\"", conf);
	}
#endif
}

TEST_BEGIN(test_stats_sanity) {
	test_skip_if(!config_stats);
#ifdef _WIN32
	test_skip("fork(2) is unavailable on Windows");
#endif
	if (child) {
		run_child();
	} else {
		run_configs();
	}
}
TEST_END

int
main(int argc, char **argv) {
	argv0 = argv[0];
	if (argc == 3 && strcmp(argv[1], "--child") == 0) {
		/* Applied after the suite's options, so it wins. */
		je_malloc_conf_2_conf_harder = argv[2];
		child = true;
	}
	return test_no_reentrancy(test_stats_sanity);
}
