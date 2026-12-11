#include "test/jemalloc_test.h"

extern cache_bin_sz_t tcache_gc_small_nremote_get(
    cache_bin_t *cache_bin, void *addr, uintptr_t *addr_min,
    uintptr_t *addr_max, szind_t szind, size_t nflush);
extern void tcache_gc_small_bin_shuffle(cache_bin_t *cache_bin,
    cache_bin_sz_t nremote, uintptr_t addr_min, uintptr_t addr_max);

static void *
test_cache_bin_init(cache_bin_t *bin, cache_bin_info_t *info,
    cache_bin_sz_t ncached_max) {
	cache_bin_info_init(info, ncached_max);

	size_t size;
	size_t alignment;
	cache_bin_info_compute_alloc(info, 1, &size, &alignment);
	void *mem = mallocx(size, MALLOCX_ALIGN(alignment));
	assert_ptr_not_null(mem, "Unexpected mallocx failure");

	size_t cur_offset = 0;
	cache_bin_preincrement(info, 1, mem, &cur_offset);
	cache_bin_init(bin, info, mem, &cur_offset);
	cache_bin_postincrement(mem, &cur_offset);
	assert_zu_eq(cur_offset, size, "Should use all requested memory");

	return mem;
}

static void
cache_bin_fill_ptrs(cache_bin_t *bin, void **ptrs, cache_bin_sz_t nfill) {
	CACHE_BIN_PTR_ARRAY_DECLARE(arr, nfill);
	cache_bin_init_ptr_array_for_fill(bin, &arr, nfill);
	for (cache_bin_sz_t i = 0; i < nfill; i++) {
		arr.ptr[i] = ptrs[i];
	}
	cache_bin_finish_fill(bin, &arr, nfill);
	expect_zu_eq(nfill, cache_bin_ncached_get_local(bin),
	    "Unexpected fill count");
}

TEST_BEGIN(test_tcache_gc_small_remote_count_and_shuffle) {
	cache_bin_t bin;
	cache_bin_info_t info;
	void *mem = test_cache_bin_init(&bin, &info, 16);

	szind_t szind = 0;
	uintptr_t anchor = ZU(0x40000000);
	size_t slab_size = bin_infos[szind].slab_size;
	void *ptrs[] = {
	    (void *)(anchor + 16),
	    (void *)(anchor + slab_size + 16),
	    (void *)(anchor + 64),
	    (void *)(anchor + TCACHE_GC_NEIGHBOR_LIMIT + PAGE),
	};
	cache_bin_fill_ptrs(&bin, ptrs, 4);

	uintptr_t addr_min;
	uintptr_t addr_max;
	cache_bin_sz_t nremote = tcache_gc_small_nremote_get(&bin,
	    (void *)anchor, &addr_min, &addr_max, szind, 2);
	expect_zu_eq(2, nremote,
	    "Should count pointers outside the local slab");
	expect_zu_eq(anchor, addr_min, "Expected slab-local lower bound");
	expect_zu_eq(anchor + slab_size, addr_max,
	    "Expected slab-local upper bound");

	tcache_gc_small_bin_shuffle(&bin, nremote, addr_min, addr_max);
	expect_ptr_eq(ptrs[0], bin.stack_head[0],
	    "Local pointer order should be preserved");
	expect_ptr_eq(ptrs[2], bin.stack_head[1],
	    "Local pointer order should be preserved");
	for (unsigned i = 2; i < 4; i++) {
		expect_true((uintptr_t)bin.stack_head[i] < addr_min
		        || (uintptr_t)bin.stack_head[i] >= addr_max,
		    "Remote pointers should be moved to the flush side");
	}

	while (cache_bin_ncached_get_local(&bin) > 0) {
		bool success;
		cache_bin_alloc(&bin, &success);
	}
	cache_bin_fill_ptrs(&bin, ptrs, 4);
	nremote = tcache_gc_small_nremote_get(&bin, (void *)anchor,
	    &addr_min, &addr_max, szind, 1);
	expect_zu_eq(1, nremote,
	    "Neighbor filtering should be used when it satisfies nflush");
	expect_zu_eq(anchor - TCACHE_GC_NEIGHBOR_LIMIT, addr_min,
	    "Expected neighbor lower bound");
	expect_zu_eq(anchor + TCACHE_GC_NEIGHBOR_LIMIT, addr_max,
	    "Expected neighbor upper bound");

	free(mem);
}
TEST_END

static nstime_t mock_time;

static void
tcache_gc_nstime_update(nstime_t *time) {
	if (nstime_compare(time, &mock_time) < 0) {
		nstime_copy(time, &mock_time);
	}
}

/* Bytes until the next GC check of one direction. */
static uint64_t
gc_wait_left(tsd_t *tsd, bool is_alloc) {
	te_data_t *te = tsd_te_datap_get_unsafe(tsd);
	/* The subtractions are intentionally susceptible to underflow. */
	if (is_alloc) {
		return te->alloc_wait[te_alloc_tcache_gc]
		    - (tsd_thread_allocated_get(tsd)
		        - tsd_thread_allocated_last_event_get(tsd));
	}
	return te->dalloc_wait[te_dalloc_tcache_gc]
	    - (tsd_thread_deallocated_get(tsd)
	        - tsd_thread_deallocated_last_event_get(tsd));
}

TEST_BEGIN(test_tcache_gc_wait) {
	uint64_t min_wait = opt_tcache_gc_incr_bytes;
	test_skip_if(min_wait == 0 || min_wait > TE_MAX_INTERVAL / 16);
	test_skip_if(opt_background_thread || opt_prof);
	tsd_t *tsd = tsd_fetch();
	test_skip_if(tcache_get(tsd) == NULL);
	tcache_slow_t *tcache_slow = tsd_tcache_slowp_get(tsd);
	uint64_t       interval = timer_scale_apply(TCACHE_GC_INTERVAL_NS);
	uint64_t       max_wait = min_wait * 16;

	nstime_init_update(&mock_time);
	nstime_iadd(&mock_time, interval);
	nstime_update_t *original_update = nstime_update;
	nstime_update = tcache_gc_nstime_update;
	/* Start on the mock clock, with no GC so far. */
	nstime_init_zero(&tcache_slow->last_gc_time);
	tsd_te_init(tsd);

	thread_alloc_event(tsd, (size_t)min_wait);
	uint64_t gc_time = nstime_ns(&mock_time);
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time), gc_time,
	    "First check should run GC");
	expect_u64_eq(gc_wait_left(tsd, true), min_wait,
	    "Start with the configured wait");
	expect_u64_eq(gc_wait_left(tsd, false), min_wait,
	    "The GC should plan the other direction too");

	nstime_iadd(&mock_time, interval / 8);
	thread_alloc_event(tsd, (size_t)(min_wait * 8));
	expect_u64_eq(gc_wait_left(tsd, true), min_wait * 8,
	    "An early check should wait at most the bytes since the GC");
	thread_dalloc_event(tsd, (size_t)(min_wait * 4));
	expect_u64_eq(gc_wait_left(tsd, false), min_wait * 4,
	    "Each direction should count its own bytes");
	thread_alloc_event(tsd, (size_t)(min_wait * 20));
	expect_u64_eq(gc_wait_left(tsd, true), max_wait, "Cap the wait");

	nstime_iadd(&mock_time, interval * 3 / 4 - interval / 8);
	uint64_t elapsed = interval * 3 / 4;
	uint64_t bytes = min_wait * 44;
	thread_alloc_event(tsd, (size_t)(min_wait * 16));
	expect_u64_eq(gc_wait_left(tsd, true),
	    bytes * (interval - elapsed) / elapsed,
	    "Aim at the time the GC is due at the rate since the GC");
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time), gc_time,
	    "No GC should run before the interval");

	nstime_iadd(&mock_time, interval / 4);
	thread_alloc_event(tsd, (size_t)gc_wait_left(tsd, true));
	gc_time = nstime_ns(&mock_time);
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time), gc_time,
	    "The check at the interval should run GC");
	expect_u64_eq(gc_wait_left(tsd, true), max_wait,
	    "Dense traffic should wait max_wait");
	expect_u64_eq(gc_wait_left(tsd, false), min_wait,
	    "Sparse traffic should start the interval small");

	nstime_iadd(&mock_time, interval);
	pre_reentrancy(tsd, NULL);
	thread_dalloc_event(tsd, (size_t)min_wait);
	post_reentrancy(tsd);
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->dalloc_wait[te_dalloc_tcache_gc],
	    TE_MIN_START_WAIT,
	    "Retry a postponed check at the next safe event");
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time), gc_time,
	    "Leave GC pending during reentrancy");
	thread_dalloc_event(tsd, sz_index2size(0));
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time),
	    nstime_ns(&mock_time), "Deallocation alone should run GC when due");
	expect_u64_eq(gc_wait_left(tsd, false), min_wait,
	    "Start a new interval at the configured wait");
	expect_u64_eq(gc_wait_left(tsd, true), min_wait,
	    "An idle direction should start the interval small");
	thread_dalloc_event(tsd, (size_t)min_wait);
	expect_u64_eq(gc_wait_left(tsd, false), min_wait,
	    "Earlier traffic should not affect the new interval");

	/* More than max_wait since the GC, but less per interval. */
	nstime_iadd(&mock_time, interval * 3 / 2);
	thread_alloc_event(tsd, (size_t)(max_wait * 6 / 5));
	expect_u64_eq(nstime_ns(&tcache_slow->last_gc_time),
	    nstime_ns(&mock_time), "A check after the interval should run GC");
	expect_u64_eq(gc_wait_left(tsd, true), min_wait,
	    "Plan from the bytes per interval, not since the GC");

	nstime_update = original_update;
}
TEST_END

int
main(void) {
	return test_no_reentrancy(
	    test_tcache_gc_small_remote_count_and_shuffle, test_tcache_gc_wait);
}
