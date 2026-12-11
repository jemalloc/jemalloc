#include "test/jemalloc_test.h"

#include "test/extent_hooks.h"

extern ehooks_t *base_ehooks_get_for_metadata(base_t *base);

static extent_hooks_t hooks_null = {
    extent_alloc_hook, NULL, /* dalloc */
    NULL,                    /* destroy */
    NULL,                    /* commit */
    NULL,                    /* decommit */
    NULL,                    /* purge_lazy */
    NULL,                    /* purge_forced */
    NULL,                    /* split */
    NULL                     /* merge */
};

static extent_hooks_t hooks_not_null = {
    extent_alloc_hook, extent_dalloc_hook, extent_destroy_hook,
    NULL, /* commit */
    extent_decommit_hook, extent_purge_lazy_hook, extent_purge_forced_hook,
    NULL, /* split */
    NULL  /* merge */
};

TEST_BEGIN(test_base_hooks_default) {
	base_t *base;
	size_t  allocated0, allocated1, edata_allocated, rtree_allocated,
	    resident, mapped, n_thp;

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base = base_new(tsdn, 0, (extent_hooks_t *)&ehooks_default_extent_hooks,
	    /* metadata_use_hooks */ true);

	if (config_stats) {
		base_stats_get(tsdn, base, &allocated0, &edata_allocated,
		    &rtree_allocated, &resident, &mapped, &n_thp);
		expect_zu_ge(allocated0, sizeof(base_t),
		    "Base header should count as allocated");
		if (opt_metadata_thp == metadata_thp_always) {
			expect_zu_gt(
			    n_thp, 0, "Base should have 1 THP at least.");
		}
	}

	expect_ptr_not_null(
	    base_alloc(tsdn, base, 42, 1), "Unexpected base_alloc() failure");

	if (config_stats) {
		base_stats_get(tsdn, base, &allocated1, &edata_allocated,
		    &rtree_allocated, &resident, &mapped, &n_thp);
		expect_zu_ge(allocated1 - allocated0, 42,
		    "At least 42 bytes were allocated by base_alloc()");
	}

	base_delete(tsdn, base);
}
TEST_END

TEST_BEGIN(test_base_hooks_null) {
	extent_hooks_t hooks_orig;
	base_t        *base;
	size_t         allocated0, allocated1, edata_allocated, rtree_allocated,
	    resident, mapped, n_thp;

	extent_hooks_prep();
	try_dalloc = false;
	try_destroy = true;
	try_decommit = false;
	try_purge_lazy = false;
	try_purge_forced = false;
	memcpy(&hooks_orig, &hooks, sizeof(extent_hooks_t));
	memcpy(&hooks, &hooks_null, sizeof(extent_hooks_t));

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base = base_new(tsdn, 0, &hooks, /* metadata_use_hooks */ true);
	expect_ptr_not_null(base, "Unexpected base_new() failure");

	if (config_stats) {
		base_stats_get(tsdn, base, &allocated0, &edata_allocated,
		    &rtree_allocated, &resident, &mapped, &n_thp);
		expect_zu_ge(allocated0, sizeof(base_t),
		    "Base header should count as allocated");
		if (opt_metadata_thp == metadata_thp_always) {
			expect_zu_gt(
			    n_thp, 0, "Base should have 1 THP at least.");
		}
	}

	expect_ptr_not_null(
	    base_alloc(tsdn, base, 42, 1), "Unexpected base_alloc() failure");

	if (config_stats) {
		base_stats_get(tsdn, base, &allocated1, &edata_allocated,
		    &rtree_allocated, &resident, &mapped, &n_thp);
		expect_zu_ge(allocated1 - allocated0, 42,
		    "At least 42 bytes were allocated by base_alloc()");
	}

	base_delete(tsdn, base);

	memcpy(&hooks, &hooks_orig, sizeof(extent_hooks_t));
}
TEST_END

TEST_BEGIN(test_base_hooks_not_null) {
	extent_hooks_t hooks_orig;
	base_t        *base;
	void          *p, *q, *r, *r_exp;

	extent_hooks_prep();
	try_dalloc = false;
	try_destroy = true;
	try_decommit = false;
	try_purge_lazy = false;
	try_purge_forced = false;
	memcpy(&hooks_orig, &hooks, sizeof(extent_hooks_t));
	memcpy(&hooks, &hooks_not_null, sizeof(extent_hooks_t));

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	did_alloc = false;
	base = base_new(tsdn, 0, &hooks, /* metadata_use_hooks */ true);
	expect_ptr_not_null(base, "Unexpected base_new() failure");
	expect_true(did_alloc, "Expected alloc");

	/*
	 * Check for tight packing at specified alignment under simple
	 * conditions.
	 */
	{
		const size_t alignments[] = {
		    1,
		    QUANTUM,
		    QUANTUM << 1,
		    CACHELINE,
		    CACHELINE << 1,
		};
		unsigned i;

		for (i = 0; i < sizeof(alignments) / sizeof(size_t); i++) {
			size_t alignment = alignments[i];
			size_t align_ceil = ALIGNMENT_CEILING(
			    alignment, QUANTUM);
			p = base_alloc(tsdn, base, 1, alignment);
			expect_ptr_not_null(
			    p, "Unexpected base_alloc() failure");
			expect_ptr_eq(p,
			    (void *)(ALIGNMENT_CEILING(
			        (uintptr_t)p, alignment)),
			    "Expected quantum alignment");
			q = base_alloc(tsdn, base, alignment, alignment);
			expect_ptr_not_null(
			    q, "Unexpected base_alloc() failure");
			expect_ptr_eq((void *)((uintptr_t)p + align_ceil), q,
			    "Minimal allocation should take up %zu bytes",
			    align_ceil);
			r = base_alloc(tsdn, base, 1, alignment);
			expect_ptr_not_null(
			    r, "Unexpected base_alloc() failure");
			expect_ptr_eq((void *)((uintptr_t)q + align_ceil), r,
			    "Minimal allocation should take up %zu bytes",
			    align_ceil);
		}
	}

	/*
	 * Allocate an object that cannot fit in the first block, then verify
	 * that the first block's remaining space is considered for subsequent
	 * allocation.
	 */
	expect_zu_ge(edata_bsize_get(&base->blocks->edata), QUANTUM,
	    "Remainder insufficient for test");
	/* Use up all but one quantum of block. */
	while (edata_bsize_get(&base->blocks->edata) > QUANTUM) {
		p = base_alloc(tsdn, base, QUANTUM, QUANTUM);
		expect_ptr_not_null(p, "Unexpected base_alloc() failure");
	}
	r_exp = edata_addr_get(&base->blocks->edata);
	expect_zu_eq(base->extent_sn_next, 1, "One extant block expected");
	q = base_alloc(tsdn, base, QUANTUM + 1, QUANTUM);
	expect_ptr_not_null(q, "Unexpected base_alloc() failure");
	expect_ptr_ne(q, r_exp, "Expected allocation from new block");
	expect_zu_eq(base->extent_sn_next, 2, "Two extant blocks expected");
	r = base_alloc(tsdn, base, QUANTUM, QUANTUM);
	expect_ptr_not_null(r, "Unexpected base_alloc() failure");
	expect_ptr_eq(r, r_exp, "Expected allocation from first block");
	expect_zu_eq(base->extent_sn_next, 2, "Two extant blocks expected");

	/*
	 * Check for proper alignment support when normal blocks are too small.
	 */
	{
		const size_t alignments[] = {HUGEPAGE, HUGEPAGE << 1};
		unsigned     i;

		for (i = 0; i < sizeof(alignments) / sizeof(size_t); i++) {
			size_t alignment = alignments[i];
			p = base_alloc(tsdn, base, QUANTUM, alignment);
			expect_ptr_not_null(
			    p, "Unexpected base_alloc() failure");
			expect_ptr_eq(p,
			    (void *)(ALIGNMENT_CEILING(
			        (uintptr_t)p, alignment)),
			    "Expected %zu-byte alignment", alignment);
		}
	}

	called_dalloc = called_destroy = called_decommit = called_purge_lazy =
	    called_purge_forced = false;
	base_delete(tsdn, base);
	expect_true(called_dalloc, "Expected dalloc call");
	expect_true(!called_destroy, "Unexpected destroy call");
	expect_true(called_decommit, "Expected decommit call");
	expect_true(called_purge_lazy, "Expected purge_lazy call");
	expect_true(called_purge_forced, "Expected purge_forced call");

	try_dalloc = true;
	try_destroy = true;
	try_decommit = true;
	try_purge_lazy = true;
	try_purge_forced = true;
	memcpy(&hooks, &hooks_orig, sizeof(extent_hooks_t));
}
TEST_END

TEST_BEGIN(test_base_ehooks_get_for_metadata_default_hook) {
	extent_hooks_prep();
	memcpy(&hooks, &hooks_not_null, sizeof(extent_hooks_t));
	base_t *base;
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base = base_new(tsdn, 0, &hooks, /* metadata_use_hooks */ false);
	ehooks_t *ehooks = base_ehooks_get_for_metadata(base);
	expect_true(ehooks_are_default(ehooks),
	    "Expected default extent hook functions pointer");
	base_delete(tsdn, base);
}
TEST_END

TEST_BEGIN(test_base_ehooks_get_for_metadata_custom_hook) {
	extent_hooks_prep();
	memcpy(&hooks, &hooks_not_null, sizeof(extent_hooks_t));
	base_t *base;
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base = base_new(tsdn, 0, &hooks, /* metadata_use_hooks */ true);
	ehooks_t *ehooks = base_ehooks_get_for_metadata(base);
	expect_ptr_eq(&hooks, ehooks_get_extent_hooks_ptr(ehooks),
	    "Expected user-specified extend hook functions pointer");
	base_delete(tsdn, base);
}
TEST_END

#define BASE_STATS_NTHREADS 4
#define BASE_STATS_NALLOCS 50000

typedef struct {
	base_t  *base;
	unsigned nfailed;
} base_stats_arg_t;

static void *
base_stats_thd(void *varg) {
	base_stats_arg_t *arg = (base_stats_arg_t *)varg;
	tsdn_t           *tsdn = tsd_tsdn(tsd_fetch());
	for (unsigned i = 0; i < BASE_STATS_NALLOCS; i++) {
		if (base_alloc_edata(tsdn, arg->base) == NULL) {
			arg->nfailed++;
		}
	}
	return NULL;
}

TEST_BEGIN(test_base_stats_concurrent) {
	test_skip_if(!config_stats);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base_t *base = base_new(tsdn, 0,
	    (extent_hooks_t *)&ehooks_default_extent_hooks,
	    /* metadata_use_hooks */ true);
	assert_ptr_not_null(base, "Unexpected base_new() failure");

	size_t allocated, edata0, edata1, edata2, rtree, resident, mapped,
	    n_thp;
	base_stats_get(tsdn, base, &allocated, &edata0, &rtree, &resident,
	    &mapped, &n_thp);
	/* Size of one edata allocation, as accounted by base_alloc_edata(). */
	assert_ptr_not_null(
	    base_alloc_edata(tsdn, base), "Unexpected base_alloc_edata() failure");
	base_stats_get(tsdn, base, &allocated, &edata1, &rtree, &resident,
	    &mapped, &n_thp);
	size_t edata_usize = edata1 - edata0;
	/* Without accounting at all the expected total below would be zero. */
	assert_zu_ge(edata_usize, EDATA_ALLOC_SIZE,
	    "Unexpected edata accounting after base_alloc_edata()");

	thd_t            thds[BASE_STATS_NTHREADS];
	base_stats_arg_t args[BASE_STATS_NTHREADS];
	for (unsigned i = 0; i < BASE_STATS_NTHREADS; i++) {
		args[i].base = base;
		args[i].nfailed = 0;
		thd_create(&thds[i], base_stats_thd, &args[i]);
	}
	for (unsigned i = 0; i < BASE_STATS_NTHREADS; i++) {
		thd_join(thds[i], NULL);
		expect_u_eq(args[i].nfailed, 0,
		    "Unexpected base_alloc_edata() failure in thread %u", i);
	}

	base_stats_get(tsdn, base, &allocated, &edata2, &rtree, &resident,
	    &mapped, &n_thp);
	expect_zu_eq(edata2 - edata1,
	    (size_t)BASE_STATS_NTHREADS * BASE_STATS_NALLOCS * edata_usize,
	    "Concurrent base_alloc_edata() calls lost edata_allocated updates");

	base_delete(tsdn, base);
}
TEST_END


static void
base_blocks_check(base_t *base, size_t alignment) {
	size_t mapped = 0;
	for (base_block_t *block = base->blocks; block != NULL;
	    block = block->next) {
		expect_zu_eq((uintptr_t)block % alignment, 0,
		    "Base block must be aligned");
		expect_zu_eq(block->size % alignment, 0,
		    "Base block size must be rounded to its alignment");
		mapped += block->size;
#ifdef _WIN32
		MEMORY_BASIC_INFORMATION info;
		assert_zu_eq(VirtualQuery(block, &info, sizeof(info)),
		    sizeof(info), "Unexpected VirtualQuery() failure");
		expect_ptr_eq(info.AllocationBase, block,
		    "Base block must begin a reservation");
		expect_u_eq(info.State, MEM_COMMIT,
		    "Windows base blocks must be committed in full");
		expect_zu_eq(info.RegionSize, block->size,
		    "Committed region must match the base block");
#endif
	}
	if (config_stats) {
		expect_zu_eq(
		    base->mapped, mapped, "Incorrect mapped accounting");
		expect_zu_le(base->allocated, base->resident,
		    "Allocated metadata must not exceed resident metadata");
		expect_zu_le(base->resident, mapped,
		    "Resident metadata must not exceed mapped metadata");
	}
}

static bool arena_create_alloc_called;

static void *
arena_create_alloc_hook(extent_hooks_t *extent_hooks, void *new_addr,
    size_t size, size_t alignment, bool *zero, bool *commit,
    unsigned arena_ind) {
	(void)extent_hooks;
	arena_create_alloc_called = true;
	return default_hooks->alloc(
	    default_hooks, new_addr, size, alignment, zero, commit, arena_ind);
}

TEST_BEGIN(test_base_block_size) {
	/* Calculate the policy independently of base_block_min_align(). */
	size_t alignment;
	if (metadata_thp_enabled()) {
		alignment = HUGEPAGE;
	} else if (!os_overcommits) {
#ifdef _WIN32
		SYSTEM_INFO info;
		GetSystemInfo(&info);
		alignment = PAGE_CEILING(info.dwAllocationGranularity);
#else
		alignment = PAGE_CEILING(os_page);
#endif
	} else {
		alignment = (size_t)2 << 20;
	}
	expect_zu_eq(base_block_min_align(), alignment,
	    "Unexpected base block minimum alignment");

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base_t *base = base_new(tsdn, 1,
	    (extent_hooks_t *)&ehooks_default_extent_hooks,
	    /* metadata_use_hooks */ true);
	assert_ptr_not_null(base, "Unexpected base_new() failure");

	size_t expected_size = sz_psz2u(QUANTUM_CEILING(sizeof(base_block_t))
	    + QUANTUM_CEILING(sizeof(base_t)));
	if (expected_size < sz_pind2sz(1)) {
		expected_size = sz_pind2sz(1);
	}
	size_t initial_size = ALIGNMENT_CEILING(expected_size, alignment);
	expect_zu_eq(base->blocks->size, initial_size,
	    "Initial base block should not reserve unnecessary metadata space");
	base_blocks_check(base, alignment);

	const size_t sizes[] = {1, ((size_t)64 << 10) - 1, (size_t)64 << 10,
	    ((size_t)64 << 10) + 1, ((size_t)2 << 20) + 1, QUANTUM};
	const size_t alignments[] = {
	    QUANTUM, CACHELINE, PAGE, PAGE, HUGEPAGE, HUGEPAGE << 1};
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		unsigned char *p = base_alloc(
		    tsdn, base, sizes[i], alignments[i]);
		assert_ptr_not_null(p, "Unexpected base_alloc() failure");
		expect_zu_eq((uintptr_t)p % alignments[i], 0,
		    "Unexpected metadata allocation alignment");
		bool zero = true;
		for (size_t j = 0; j < sizes[i]; j++) {
			if (p[j] != 0) {
				zero = false;
				break;
			}
		}
		expect_true(zero, "Metadata allocation must be zeroed");
		memset(p, 0xa5, sizes[i]);
		base_blocks_check(base, alignment);
		if (i == 3 && initial_size < ((size_t)2 << 20)) {
			expect_zu_lt(base->blocks->size, (size_t)2 << 20,
			    "Small base growth should stay below 2 MiB");
		}
	}
	expect_ptr_not_null(base->blocks->next,
	    "Large metadata requests should exercise block growth");
	base_delete(tsdn, base);

	/*
	 * Exercise ehooks_default_alloc_impl() with arena == NULL during
	 * arena creation so its alignment assertion is checked under the
	 * active metadata_thp and overcommit policy.
	 */
	extent_hooks_prep();
	extent_hooks_t  hooks_create = *default_hooks;
	extent_hooks_t *hooks_create_ptr = &hooks_create;
	hooks_create.alloc = arena_create_alloc_hook;
	arena_create_alloc_called = false;
	unsigned arena_ind;
	size_t   sz = sizeof(arena_ind);
	expect_d_eq(mallctl("arenas.create", &arena_ind, &sz, &hooks_create_ptr,
	                sizeof(hooks_create_ptr)),
	    0, "Unexpected arenas.create failure");
	expect_true(arena_create_alloc_called,
	    "Expected arenas.create to invoke custom alloc hook");
	size_t mib[3];
	size_t miblen = sizeof(mib) / sizeof(size_t);
	expect_d_eq(mallctlnametomib("arena.0.destroy", mib, &miblen), 0,
	    "Unexpected mallctlnametomib() failure");
	mib[1] = arena_ind;
	expect_d_eq(mallctlbymib(mib, miblen, NULL, NULL, NULL, 0), 0,
	    "Unexpected arena.<i>.destroy failure");
}
TEST_END

int
main(void) {
	return test(test_base_block_size, test_base_hooks_default,
	    test_base_hooks_null, test_base_hooks_not_null,
	    test_base_ehooks_get_for_metadata_default_hook,
	    test_base_ehooks_get_for_metadata_custom_hook,
	    test_base_stats_concurrent);
}
