#include "test/jemalloc_test.h"

static void
assert_small_allocation_sampled(void *ptr, size_t size) {
	assert_ptr_not_null(ptr, "Unexpected malloc failure");
	assert_zu_le(size, SC_SMALL_MAXCLASS, "Unexpected large size class");
	edata_t *edata = emap_edata_lookup(TSDN_NULL, &arena_emap_global, ptr);
	assert_ptr_not_null(edata, "Unable to find edata for allocation");
	expect_false(edata_slab_get(edata),
	    "Sampled small allocations should not be placed on slabs");
	expect_ptr_eq(edata_base_get(edata), ptr,
	    "Sampled allocations should be page-aligned");
	expect_zu_eq(edata_usize_get(edata), size,
	    "Edata usize did not match requested size");
	expect_zu_eq(edata_size_get(edata), PAGE_CEILING(size) + sz_large_pad,
	    "Edata actual size was not a multiple of PAGE");
	prof_tctx_t *prof_tctx = edata_prof_tctx_get(edata);
	expect_ptr_not_null(prof_tctx, "Edata had null prof_tctx");
	expect_ptr_not_null(prof_tctx->tdata,
	    "Edata had null prof_tdata despite being sampled");
}

TEST_BEGIN(test_profile_small_allocations) {
	test_skip_if(!config_prof);

	for (szind_t index = 0; index < SC_NBINS; index++) {
		size_t size = sz_index2size(index);
		void  *ptr = malloc(size);
		assert_small_allocation_sampled(ptr, size);
		free(ptr);
	}
}
TEST_END

TEST_BEGIN(test_profile_small_allocations_sdallocx) {
	test_skip_if(!config_prof);

	for (szind_t index = 0; index < SC_NBINS; index++) {
		size_t size = sz_index2size(index);
		void  *ptr = malloc(size);
		assert_small_allocation_sampled(ptr, size);
		/*
		 * While free calls into ifree, sdallocx calls into isfree,
		 * This test covers the isfree path to make sure promoted small
		 * allocs are handled properly.
		 */
		sdallocx(ptr, size, 0);
	}
}
TEST_END

TEST_BEGIN(test_profile_small_reallocations_growing) {
	test_skip_if(!config_prof);

	void *ptr = NULL;
	for (szind_t index = 0; index <= SC_NBINS; index++) {
		size_t size = sz_index2size(index);
		ptr = realloc(ptr, size);
		/*
		 * When index reaches SC_NBINS, it is no longer a small alloc,
		 * we still want to test the realloc from a small alloc to a
		 * large one, but we should not assert_small_allocation_sampled
		 * on it.
		 */
		if (index == SC_NBINS) {
			break;
		}
		assert_small_allocation_sampled(ptr, size);
	}
}
TEST_END

TEST_BEGIN(test_profile_small_reallocations_shrinking) {
	test_skip_if(!config_prof);

	void *ptr = NULL;
	for (szind_t index = SC_NBINS; index-- > 0;) {
		size_t size = sz_index2size(index);
		ptr = realloc(ptr, size);
		assert_small_allocation_sampled(ptr, size);
	}
}
TEST_END

TEST_BEGIN(test_profile_small_reallocations_same_size_class) {
	test_skip_if(!config_prof);

	for (szind_t index = 0; index < SC_NBINS; index++) {
		size_t size = sz_index2size(index);
		void  *ptr = malloc(size);
		assert_small_allocation_sampled(ptr, size);
		ptr = realloc(ptr, size - 1);
		assert_small_allocation_sampled(ptr, size);
		free(ptr);
	}
}
TEST_END

static uint64_t
sample_wait_far(tsd_t *tsd) {
	(void)tsd;
	return (uint64_t)1 << 30;
}

TEST_BEGIN(test_profile_small_reallocations_sample_change) {
	test_skip_if(!config_prof);

	tsd_t *tsd = tsd_fetch();
	uint64_t (*old_wait)(tsd_t *) = prof_sample_te_handler.new_event_wait;
	void *sampled = malloc(64);
	assert_small_allocation_sampled(sampled, 64);

	/* With no sample due, a same-class realloc retires the sample. */
	prof_sample_te_handler.new_event_wait = &sample_wait_far;
	tsd_te_init(tsd);
	void *unsampled = malloc(8);
	sampled = realloc(sampled, 60);
	prof_info_t prof_info;
	prof_info_get(tsd, sampled, NULL, &prof_info);
	expect_ptr_eq(prof_info.alloc_tctx, PROF_TCTX_SENTINEL,
	    "Same-class realloc should retire the sample");

	/* With a sample due, a same-class realloc is sampled. */
	prof_sample_te_handler.new_event_wait = old_wait;
	tsd_te_init(tsd);
	unsampled = realloc(unsampled, 7);
	assert_small_allocation_sampled(unsampled, 8);
	free(sampled);
	free(unsampled);
}
TEST_END

static size_t
arena_allocated_get(unsigned arena_ind, const char *kind) {
	uint64_t epoch = 1;
	expect_d_eq(mallctl("epoch", NULL, NULL, (void *)&epoch, sizeof(epoch)),
	    0, "Unexpected mallctl failure");

	char name[64];
	malloc_snprintf(name, sizeof(name), "stats.arenas.%u.%s.allocated",
	    arena_ind, kind);
	size_t allocated;
	size_t sz = sizeof(allocated);
	expect_d_eq(mallctl(name, (void *)&allocated, &sz, NULL, 0), 0,
	    "Unexpected mallctl failure");
	return allocated;
}

TEST_BEGIN(test_profile_small_allocations_stats) {
	test_skip_if(!config_prof);
	test_skip_if(!config_stats);

	unsigned arena_ind;
	size_t   sz = sizeof(arena_ind);
	expect_d_eq(mallctl("arenas.create", (void *)&arena_ind, &sz, NULL, 0),
	    0, "Unexpected mallctl failure");
	int   flags = MALLOCX_ARENA(arena_ind) | MALLOCX_TCACHE_NONE;
	void *ptrs[SC_NBINS_MAX];

	size_t small = 0;
	size_t large = 0;
	for (szind_t index = 0; index < SC_NBINS; index++) {
		size_t size = sz_index2size(index);
		ptrs[index] = mallocx(size, flags);
		assert_small_allocation_sampled(ptrs[index], size);
		/* The largest classes round up to a large one. */
		if (PAGE_CEILING(size) < SC_LARGE_MINCLASS) {
			small += size;
		} else {
			large += SC_LARGE_MINCLASS;
		}
		expect_zu_eq(arena_allocated_get(arena_ind, "small"), small,
		    "Wrong small bytes after allocating size %zu", size);
		expect_zu_eq(arena_allocated_get(arena_ind, "large"), large,
		    "Wrong large bytes after allocating size %zu", size);
	}

	/* Free one, move one, and leave the others for the reset. */
	dallocx(ptrs[0], flags);
	small -= sz_index2size(0);
	expect_zu_eq(arena_allocated_get(arena_ind, "small"), small,
	    "Wrong small bytes after a free");
	ptrs[1] = rallocx(ptrs[1], sz_index2size(2), flags);
	assert_small_allocation_sampled(ptrs[1], sz_index2size(2));
	small += sz_index2size(2) - sz_index2size(1);
	expect_zu_eq(arena_allocated_get(arena_ind, "small"), small,
	    "Wrong small bytes after a reallocation");

	char name[32];
	malloc_snprintf(name, sizeof(name), "arena.%u.reset", arena_ind);
	expect_d_eq(mallctl(name, NULL, NULL, NULL, 0), 0,
	    "Unexpected mallctl failure");
	expect_zu_eq(arena_allocated_get(arena_ind, "small"), 0,
	    "Resetting the arena should leave no small bytes");
	expect_zu_eq(arena_allocated_get(arena_ind, "large"), 0,
	    "Resetting the arena should leave no large bytes");
}
TEST_END

int
main(void) {
	return test(test_profile_small_allocations,
	    test_profile_small_allocations_sdallocx,
	    test_profile_small_reallocations_growing,
	    test_profile_small_reallocations_shrinking,
	    test_profile_small_reallocations_same_size_class,
	    test_profile_small_reallocations_sample_change,
	    test_profile_small_allocations_stats);
}
