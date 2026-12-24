#include "test/jemalloc_test.h"
#include "test/san.h"

#include "jemalloc/internal/safety_check.h"

bool fake_abort_called;
void
fake_abort(const char *message) {
	(void)message;
	fake_abort_called = true;
}

static void
test_double_free_pre(void) {
	test_hooks_safety_check_abort = &fake_abort;
	fake_abort_called = false;
}

static void
test_double_free_post(void) {
	expect_b_eq(fake_abort_called, true, "Double-free check didn't fire.");
	test_hooks_safety_check_abort = NULL;
}

static bool
tcache_enabled(void) {
	bool   enabled;
	size_t sz = sizeof(enabled);
	assert_d_eq(mallctl("thread.tcache.enabled", &enabled, &sz, NULL, 0), 0,
	    "Unexpected mallctl failure");
	return enabled;
}

static bool
can_test_hpa(void) {
	return opt_hpa && opt_san_guard_large == 0
	    && !(opt_zero && SC_LARGE_MINCLASS >= opt_calloc_madvise_threshold);
}

static char *
do_large_malloc(bool tcache, bool hpa) {
	bool   old_hpa = opt_hpa;
	size_t old_max_alloc = opt_hpa_opts.slab_max_alloc;
	opt_hpa = hpa;
	opt_hpa_opts.slab_max_alloc = HUGEPAGE;
	unsigned arena;
	size_t   sz = sizeof(arena);
	int      err = mallctl("arenas.create", &arena, &sz, NULL, 0);
	opt_hpa = old_hpa;
	opt_hpa_opts.slab_max_alloc = old_max_alloc;
	assert_d_eq(err, 0, "Failed to create an arena");

	/* Arena creation can populate the tcache through reentrancy hooks. */
	if (tcache) {
		assert_d_eq(mallctl("thread.tcache.flush", NULL, NULL, NULL, 0),
		    0, "Failed to flush tcache");
	}
	int   flags = MALLOCX_ARENA(arena) | (tcache ? 0 : MALLOCX_TCACHE_NONE);
	char *ptr = mallocx(SC_LARGE_MINCLASS, flags);
	assert_ptr_not_null(ptr, "Allocation failed");
	edata_t *edata = emap_edata_lookup(
	    tsdn_fetch(), &arena_emap_global, ptr);
	assert_u_eq(edata_pai_get(edata), hpa ? EXTENT_PAI_HPA : EXTENT_PAI_PAC,
	    "Unexpected page allocator");
	return ptr;
}

TEST_BEGIN(test_large_double_free_tcache) {
	test_skip_if(!config_opt_safety_checks);
	/* Debug assertions can fire before the safety check. */
	test_skip_if(config_debug);
	test_skip_if(!tcache_enabled());

	unsigned nbackends = can_test_hpa() ? 2 : 1;
	for (unsigned hpa = 0; hpa < nbackends; hpa++) {
		char *ptr = do_large_malloc(true, hpa != 0);
		bool  guarded = extent_is_guarded(tsdn_fetch(), ptr);
		test_double_free_pre();
		free(ptr);
		if (!guarded) {
			free(ptr);
		} else {
			/* Guarded extents may unmap before the second free. */
			fake_abort_called = true;
		}
		mallctl("thread.tcache.flush", NULL, NULL, NULL, 0);
		test_double_free_post();
	}
}
TEST_END

TEST_BEGIN(test_large_double_free_no_tcache) {
	test_skip_if(!config_opt_safety_checks);
	test_skip_if(config_debug);

	unsigned nbackends = can_test_hpa() ? 2 : 1;
	for (unsigned hpa = 0; hpa < nbackends; hpa++) {
		char *ptr = do_large_malloc(false, hpa != 0);
		bool  guarded = extent_is_guarded(tsdn_fetch(), ptr);
		test_double_free_pre();
		dallocx(ptr, MALLOCX_TCACHE_NONE);
		if (!guarded) {
			dallocx(ptr, MALLOCX_TCACHE_NONE);
		} else {
			/* Guarded extents may unmap before the second free. */
			fake_abort_called = true;
		}
		test_double_free_post();
	}
}
TEST_END

TEST_BEGIN(test_small_double_free_tcache) {
	test_skip_if(!config_debug);
	test_skip_if(opt_debug_double_free_max_scan == 0);
	test_skip_if(!tcache_enabled());

	test_double_free_pre();
	char *ptr = malloc(1);
	bool  guarded = extent_is_guarded(tsdn_fetch(), ptr);
	free(ptr);
	if (!guarded) {
		free(ptr);
	} else {
		/*
		 * Skip because guarded extents may unguard immediately on
		 * deallocation, in which case the second free will crash before
		 * reaching the intended safety check.
		 */
		fake_abort_called = true;
	}
	mallctl("thread.tcache.flush", NULL, NULL, NULL, 0);
	test_double_free_post();
}
TEST_END

TEST_BEGIN(test_small_double_free_arena) {
	test_skip_if(!config_debug);
	test_skip_if(!tcache_enabled());

	test_double_free_pre();
	/*
	 * Allocate one more pointer to keep the slab partially used after
	 * flushing the cache.
	 */
	char *ptr1 = malloc(1);
	char *ptr = malloc(1);
	bool  guarded = extent_is_guarded(tsdn_fetch(), ptr);
	free(ptr);
	if (!guarded) {
		mallctl("thread.tcache.flush", NULL, NULL, NULL, 0);
		free(ptr);
	} else {
		/*
		 * Skip because guarded extents may unguard immediately on
		 * deallocation, in which case the second free will crash before
		 * reaching the intended safety check.
		 */
		fake_abort_called = true;
	}
	test_double_free_post();
	free(ptr1);
}
TEST_END

int
main(void) {
	bool old_hpa = opt_hpa;
	/* Initialize the HPA central before the per-arena option overrides. */
	opt_hpa = hpa_supported();
	int ret = test(test_large_double_free_no_tcache,
	    test_large_double_free_tcache, test_small_double_free_tcache,
	    test_small_double_free_arena);
	opt_hpa = old_hpa;
	return ret;
}
