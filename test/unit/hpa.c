#include "test/jemalloc_test.h"

#include "jemalloc/internal/deferral.h"
#include "jemalloc/internal/hpa.h"
#include "jemalloc/internal/hpa_utils.h"
#include "jemalloc/internal/nstime.h"

#define SHARD_IND 111

#define ALLOC_MAX (HUGEPAGE)

typedef struct test_data_s test_data_t;
struct test_data_s {
	/*
	 * Must be the first member -- we convert back and forth between the
	 * test_data_t and the hpa_shard_t;
	 */
	hpa_shard_t   shard;
	hpa_central_t central;
	base_t       *base;
	edata_cache_t shard_edata_cache;

	emap_t emap;
};

static hpa_shard_opts_t test_hpa_shard_opts_default = {
    /* slab_max_alloc */
    ALLOC_MAX,
    /* hugification_threshold */
    HUGEPAGE,
    /* dirty_mult */
    FXP_INIT_PERCENT(25),
    /* deferral_allowed */
    false,
    /* hugify_delay_ms */
    10 * 1000,
    /* hugify_sync */
    false,
    /* min_purge_interval_ms */
    5 * 1000,
    /* purge_threshold */
    1,
    /* hugify_style */
    hpa_hugify_style_lazy};

static hpa_shard_opts_t test_hpa_shard_opts_purge = {
    /* slab_max_alloc */
    HUGEPAGE,
    /* hugification_threshold */
    0.9 * HUGEPAGE,
    /* dirty_mult */
    FXP_INIT_PERCENT(11),
    /* deferral_allowed */
    true,
    /* hugify_delay_ms */
    0,
    /* hugify_sync */
    false,
    /* min_purge_interval_ms */
    5 * 1000,
    /* purge_threshold */
    1,
    /* hugify_style */
    hpa_hugify_style_lazy};

static hpa_shard_opts_t
test_hpa_shard_opts_aggressive() {
	return (hpa_shard_opts_t){

		/* slab_max_alloc */
	    HUGEPAGE,
	    /* hugification_threshold */
	    0.9 * HUGEPAGE,
	    /* dirty_mult */
	    FXP_INIT_PERCENT(11),
	    /* deferral_allowed */
	    true,
	    /* hugify_delay_ms */
	    0,
	    /* hugify_sync */
	    false,
	    /* min_purge_interval_ms */
	    5,
	    /* purge_threshold */
	    HUGEPAGE - 5 * PAGE,
	    /* hugify_style */
	    hpa_hugify_style_eager};
}

static hpa_shard_t *
create_test_data_with_sec(const hpa_hooks_t *hooks, hpa_shard_opts_t *opts,
    const sec_opts_t *sec_opts) {
	bool    err;
	base_t *base = base_new(TSDN_NULL, /* ind */ SHARD_IND,
	    &ehooks_default_extent_hooks, /* metadata_use_hooks */ true);
	assert_ptr_not_null(base, "");

	test_data_t *test_data = malloc(sizeof(test_data_t));
	assert_ptr_not_null(test_data, "");

	test_data->base = base;

	err = edata_cache_init(&test_data->shard_edata_cache, base);
	assert_false(err, "");

	err = emap_init(&test_data->emap, test_data->base, /* zeroed */ false);
	assert_false(err, "");

	err = hpa_central_init(&test_data->central, test_data->base, hooks);
	assert_false(err, "");
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	err = hpa_shard_init(tsdn, &test_data->shard, &test_data->central,
	    &test_data->emap, test_data->base, &test_data->shard_edata_cache,
	    SHARD_IND, opts, sec_opts);
	assert_false(err, "");

	return (hpa_shard_t *)test_data;
}

static hpa_shard_t *
create_test_data(const hpa_hooks_t *hooks, hpa_shard_opts_t *opts) {
	sec_opts_t sec_opts = {0};
	return create_test_data_with_sec(hooks, opts, &sec_opts);
}

static void
destroy_test_data(hpa_shard_t *shard) {
	test_data_t *test_data = (test_data_t *)shard;
	base_delete(TSDN_NULL, test_data->base);
	/*
	 * HPA operations populate the TSD rtree context with leaf pointers from
	 * the private emap.  Invalidate them before the next test creates a new
	 * emap, which may reuse the same address range.
	 */
	rtree_ctx_data_init(tsd_rtree_ctx(tsd_fetch()));
	free(test_data);
}

TEST_BEGIN(test_alloc_max) {
	test_skip_if(!hpa_supported());

	hpa_shard_t *shard = create_test_data(
	    &hpa_hooks_default, &test_hpa_shard_opts_default);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	edata_t *edata;

	/* Small max */
	bool deferred_work_generated = false;
	edata = hpa_alloc(tsdn, shard, ALLOC_MAX, PAGE, false, false,
	    /* frequent_reuse */ false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Allocation of small max failed");

	edata = hpa_alloc(tsdn, shard, ALLOC_MAX + PAGE, PAGE, false,
	    false, /* frequent_reuse */ false, &deferred_work_generated);
	expect_ptr_null(edata, "Allocation of larger than small max succeeded");

	edata = hpa_alloc(tsdn, shard, ALLOC_MAX, PAGE, false, false,
	    /* frequent_reuse */ true, &deferred_work_generated);
	expect_ptr_not_null(edata, "Allocation of frequent reused failed");

	edata = hpa_alloc(tsdn, shard, HUGEPAGE, PAGE, false, false,
	    /* frequent_reuse */ true, &deferred_work_generated);
	expect_ptr_not_null(edata, "Allocation of frequent reused failed");

	edata = hpa_alloc(tsdn, shard, HUGEPAGE + PAGE, PAGE, false,
	    false, /* frequent_reuse */ true, &deferred_work_generated);
	expect_ptr_null(edata, "Allocation of larger than hugepage succeeded");

	destroy_test_data(shard);
}
TEST_END

typedef struct mem_contents_s mem_contents_t;
struct mem_contents_s {
	uintptr_t my_addr;
	size_t    size;
	edata_t  *my_edata;
	rb_node(mem_contents_t) link;
};

static int
mem_contents_cmp(const mem_contents_t *a, const mem_contents_t *b) {
	return (a->my_addr > b->my_addr) - (a->my_addr < b->my_addr);
}

typedef rb_tree(mem_contents_t) mem_tree_t;
rb_gen(static, mem_tree_, mem_tree_t, mem_contents_t, link, mem_contents_cmp);

static void
node_assert_ordered(mem_contents_t *a, mem_contents_t *b) {
	assert_zu_lt(a->my_addr, a->my_addr + a->size, "Overflow");
	assert_zu_le(a->my_addr + a->size, b->my_addr, "");
}

static void
node_check(mem_tree_t *tree, mem_contents_t *contents) {
	edata_t *edata = contents->my_edata;
	assert_ptr_eq(contents, (void *)contents->my_addr, "");
	assert_ptr_eq(contents, edata_base_get(edata), "");
	assert_zu_eq(contents->size, edata_size_get(edata), "");
	assert_ptr_eq(contents->my_edata, edata, "");

	mem_contents_t *next = mem_tree_next(tree, contents);
	if (next != NULL) {
		node_assert_ordered(contents, next);
	}
	mem_contents_t *prev = mem_tree_prev(tree, contents);
	if (prev != NULL) {
		node_assert_ordered(prev, contents);
	}
}

static void
node_insert(mem_tree_t *tree, edata_t *edata, size_t npages) {
	mem_contents_t *contents = (mem_contents_t *)edata_base_get(edata);
	contents->my_addr = (uintptr_t)edata_base_get(edata);
	contents->size = edata_size_get(edata);
	contents->my_edata = edata;
	mem_tree_insert(tree, contents);
	node_check(tree, contents);
}

static void
node_remove(mem_tree_t *tree, edata_t *edata) {
	mem_contents_t *contents = (mem_contents_t *)edata_base_get(edata);
	node_check(tree, contents);
	mem_tree_remove(tree, contents);
}

TEST_BEGIN(test_stress) {
	test_skip_if(!hpa_supported());

	hpa_shard_t *shard = create_test_data(
	    &hpa_hooks_default, &test_hpa_shard_opts_default);

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	const size_t nlive_edatas_max = 500;
	size_t       nlive_edatas = 0;
	edata_t    **live_edatas = calloc(nlive_edatas_max, sizeof(edata_t *));
	/*
	 * Nothing special about this constant; we're only fixing it for
	 * consistency across runs.
	 */
	size_t prng_state = (size_t)0x76999ffb014df07c;

	mem_tree_t tree;
	mem_tree_new(&tree);

	bool deferred_work_generated = false;

	for (size_t i = 0; i < 100 * 1000; i++) {
		size_t operation = prng_range_zu(&prng_state, 2);
		if (operation == 0) {
			/* Alloc */
			if (nlive_edatas == nlive_edatas_max) {
				continue;
			}

			/*
			 * We make sure to get an even balance of small and
			 * large allocations.
			 */
			size_t npages_min = 1;
			size_t npages_max = ALLOC_MAX / PAGE;
			size_t npages = npages_min
			    + prng_range_zu(
			        &prng_state, npages_max - npages_min);
			edata_t *edata = hpa_alloc(tsdn, shard,
			    npages * PAGE, PAGE, false, false, false,
			    &deferred_work_generated);
			assert_ptr_not_null(
			    edata, "Unexpected allocation failure");
			live_edatas[nlive_edatas] = edata;
			nlive_edatas++;
			node_insert(&tree, edata, npages);
		} else {
			/* Free. */
			if (nlive_edatas == 0) {
				continue;
			}
			size_t victim = prng_range_zu(
			    &prng_state, nlive_edatas);
			edata_t *to_free = live_edatas[victim];
			live_edatas[victim] = live_edatas[nlive_edatas - 1];
			nlive_edatas--;
			node_remove(&tree, to_free);
			hpa_dalloc(tsdn, shard, to_free,
			    &deferred_work_generated);
		}
	}

	size_t ntreenodes = 0;
	for (mem_contents_t *contents = mem_tree_first(&tree); contents != NULL;
	    contents = mem_tree_next(&tree, contents)) {
		ntreenodes++;
		node_check(&tree, contents);
	}
	expect_zu_eq(ntreenodes, nlive_edatas, "");

	/*
	 * Test hpa_shard_destroy, which requires as a precondition that all its
	 * extents have been deallocated.
	 */
	for (size_t i = 0; i < nlive_edatas; i++) {
		edata_t *to_free = live_edatas[i];
		node_remove(&tree, to_free);
		hpa_dalloc(tsdn, shard, to_free, &deferred_work_generated);
	}
	hpa_shard_destroy(tsdn, shard);

	free(live_edatas);
	destroy_test_data(shard);
}
TEST_END

static uintptr_t defer_bump_ptr = HUGEPAGE * 123;
static void *
defer_test_map(size_t size) {
	void *result = (void *)defer_bump_ptr;
	defer_bump_ptr += size;
	return result;
}

static void
defer_test_unmap(void *ptr, size_t size) {
	(void)ptr;
	(void)size;
}

static size_t ndefer_purge_calls = 0;
static size_t npurge_size = 0;
static void
defer_test_purge(void *ptr, size_t size) {
	(void)ptr;
	npurge_size = size;
	++ndefer_purge_calls;
}

static size_t ndefer_vec_purge_calls = 0;
static bool
defer_vectorized_purge(void *vec, size_t vlen, size_t nbytes) {
	(void)vec;
	(void)vlen;
	(void)nbytes;
	++ndefer_purge_calls;
	++ndefer_vec_purge_calls;
	return false;
}

static bool defer_vec_purge_didfail = false;
static bool
defer_vectorized_purge_fail(void *vec, size_t vlen, size_t nbytes) {
	(void)vec;
	(void)vlen;
	(void)nbytes;
	defer_vec_purge_didfail = true;
	return true;
}

static size_t ndefer_hugify_calls = 0;
static bool
defer_test_hugify(void *ptr, size_t size, bool sync) {
	++ndefer_hugify_calls;
	return false;
}

static size_t ndefer_dehugify_calls = 0;
static void
defer_test_dehugify(void *ptr, size_t size) {
	++ndefer_dehugify_calls;
}

static nstime_t defer_curtime;
static void
defer_test_curtime(nstime_t *r_time, bool first_reading) {
	*r_time = defer_curtime;
}

static uint64_t
defer_test_ms_since(nstime_t *past_time) {
	return (nstime_ns(&defer_curtime) - nstime_ns(past_time)) / 1000 / 1000;
}

static void
hpa_test_hooks_defer_init(hpa_hooks_t *hooks) {
	hooks->map = &defer_test_map;
	hooks->unmap = &defer_test_unmap;
	hooks->purge = &defer_test_purge;
	hooks->hugify = &defer_test_hugify;
	hooks->dehugify = &defer_test_dehugify;
	hooks->curtime = &defer_test_curtime;
	hooks->ms_since = &defer_test_ms_since;
	hooks->vectorized_purge = &defer_vectorized_purge;
}

TEST_BEGIN(test_sec_trim_disabled) {
	test_skip_if(!hpa_supported());
	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	sec_opts_t sec_opts = {1, 8 * PAGE, 64 * PAGE, false};
	nstime_init(&defer_curtime, 0);
	hpa_shard_t *shard = create_test_data_with_sec(&hooks, &opts, &sec_opts);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	bool generated = false;
	edata_t *live = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &generated);
	assert_ptr_not_null(live, "Allocation succeeds");
	sec_bin_t *bin = &shard->sec.bins[0];
	size_t cached = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	expect_zu_gt(cached, 0, "Real SEC fill");
	ndefer_purge_calls = 0;
	nstime_init2(&defer_curtime, 5, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	nstime_init2(&defer_curtime, 6, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED), cached,
	    "Background maintenance does not trim when disabled");
	expect_u64_eq(nstime_ns(&shard->last_purge), 0,
	    "Empty attempts preserve the original last-purge timestamp");
	expect_u64_eq(shard->stats.npurge_passes, 2,
	    "Original empty purge attempts are not spaced by trimming");
	hpa_shard_set_deferral_allowed(tsdn, shard, false);
	edata_t *probe = hpa_alloc(tsdn, shard, 9 * PAGE, PAGE, false,
	    false, false, &generated);
	assert_ptr_not_null(probe, "Foreground backend allocation");
	hpa_dalloc(tsdn, shard, probe, &generated);
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED), cached,
	    "Foreground maintenance leaves disabled SEC inventory intact");
	expect_zu_gt(ndefer_purge_calls, 0, "Ordinary dirty-page purging still runs");
	hpa_dalloc(tsdn, shard, live, &generated);
	hpa_shard_flush(tsdn, shard);
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED), 0,
	    "Explicit flushing still drains disabled SEC");
	hpa_shard_destroy(tsdn, shard);
	ndefer_purge_calls = 0;
	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_sec_trim_before_purge) {
	test_skip_if(!hpa_supported());
	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	sec_opts_t sec_opts = {1, 8 * PAGE, 64 * PAGE, true};
	nstime_init(&defer_curtime, 0);
	hpa_shard_t *shard = create_test_data_with_sec(&hooks, &opts,
	    &sec_opts);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	bool generated = false;
	edata_t *live = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &generated);
	assert_ptr_not_null(live, "Allocation must succeed");
	sec_bin_t *bin = &shard->sec.bins[0];
	size_t cached = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	expect_zu_gt(cached, 0, "Speculative allocation fills SEC");
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, shard),
	    DEFERRED_WORK_MAX, "SEC adds no background deadline");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED),
	    cached, "First pass observes fresh inventory");
	for (size_t sec = 1, remaining = cached / PAGE; sec <= 3; sec++) {
		nstime_init2(&defer_curtime, sec, 0);
		hpa_shard_do_deferred_work(tsdn, shard);
		remaining /= 2;
		expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED),
		    remaining * PAGE, "Background passes gradually drain inventory");
	}
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED), 0,
	    "Repeated passes return the final extent");
	expect_zu_eq(psset_nactive(&shard->psset), 1,
	    "Live allocation stays reserved");
	expect_zu_eq(psset_ndirty(&shard->psset), cached / PAGE,
	    "SEC inventory is dirty before the purge interval passes");
	expect_u64_eq(shard->stats.npurges, 0, "Physical purge respects interval");
	nstime_init2(&defer_curtime, 5, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(psset_ndirty(&shard->psset), 0,
	    "Detached SEC pages are purgeable");
	expect_u64_gt(shard->stats.npurges, 0, "Actual purge occurred");
	expect_zu_eq(edata_size_get(live), PAGE, "Live metadata preserved");

	hpa_dalloc(tsdn, shard, live, &generated);
	expect_false(generated, "Cached return adds no notification");
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, shard),
	    DEFERRED_WORK_MAX, "Cached return adds no deadline");
	nstime_init2(&defer_curtime, 6, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(psset_nactive(&shard->psset), 1, "Observe newly returned extent");
	nstime_init2(&defer_curtime, 7, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(psset_nactive(&shard->psset), 0, "Return the final cached extent");
	expect_zu_eq(psset_ndirty(&shard->psset), 1,
	    "Physical purge still respects interval after actual purge");
	nstime_init2(&defer_curtime, 10, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(psset_nactive(&shard->psset), 0, "All inventory returned");
	expect_zu_eq(psset_ndirty(&shard->psset), 0, "Empty pageslab purged");

	live = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false, false,
	    &generated);
	assert_ptr_not_null(live, "Allocation must succeed");
	hpa_dalloc(tsdn, shard, live, &generated);
	cached = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	hpa_shard_set_deferral_allowed(tsdn, shard, false);
	nstime_init2(&defer_curtime, 15, 0);
	edata_t *probe = hpa_alloc(tsdn, shard, 9 * PAGE, PAGE, false,
	    false, false, &generated);
	assert_ptr_not_null(probe, "Foreground backend allocation");
	hpa_dalloc(tsdn, shard, probe, &generated);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED),
	    cached, "Deferral-off maintenance does not trim SEC");
	hpa_shard_flush(tsdn, shard);
	expect_zu_eq(psset_nactive(&shard->psset), 0, "Explicit flush still works");
	hpa_shard_destroy(tsdn, shard);
	ndefer_purge_calls = 0;
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_defer_time) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	bool deferred_work_generated = false;

	nstime_init(&defer_curtime, 0);
	tsdn_t  *tsdn = tsd_tsdn(tsd_fetch());
	edata_t **edatas = malloc(HUGEPAGE_PAGES * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < (int)HUGEPAGE_PAGES; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");

	/* Hugification delay is set to 10 seconds in options. */
	nstime_init2(&defer_curtime, 11, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_hugify_calls, "Failed to hugify");

	ndefer_hugify_calls = 0;

	/* Purge.  Recall that dirty_mult is .25. */
	for (int i = 0; i < (int)HUGEPAGE_PAGES / 2; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}

	hpa_shard_do_deferred_work(tsdn, shard);

	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(1, ndefer_dehugify_calls, "Should have dehugified");
	expect_zu_eq(1, ndefer_purge_calls, "Should have purged");
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	ndefer_purge_calls = 0;

	/*
	 * Refill the page.  We now meet the hugification threshold; we should
	 * be marked for pending hugify.
	 */
	for (int i = 0; i < (int)HUGEPAGE_PAGES / 2; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/*
	 * We would be ineligible for hugification, had we not already met the
	 * threshold before dipping below it.
	 */
	hpa_dalloc(tsdn, shard, edatas[0], &deferred_work_generated);
	/* Wait for the threshold again. */
	nstime_init2(&defer_curtime, 22, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_hugify_calls, "Failed to hugify");
	expect_zu_eq(0, ndefer_dehugify_calls, "Unexpected dehugify");
	expect_zu_eq(0, ndefer_purge_calls, "Unexpected purge");
	ndefer_hugify_calls = 0;

	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_purge_no_infinite_loop) {
	test_skip_if(!hpa_supported());

	hpa_shard_t *shard = create_test_data(
	    &hpa_hooks_default, &test_hpa_shard_opts_purge);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	/*
	 * This is not arbitrary value, it is chosen to met hugification
	 * criteria for huge page and at the same time do not allow hugify page
	 * without triggering a purge.
	 */
	const size_t npages = test_hpa_shard_opts_purge.hugification_threshold
	        / PAGE
	    + 1;
	const size_t size = npages * PAGE;

	bool     deferred_work_generated = false;
	edata_t *edata = hpa_alloc(tsdn, shard, size, PAGE,
	    /* zero */ false, /* guarded */ false, /* frequent_reuse */ false,
	    &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected alloc failure");

	hpa_shard_do_deferred_work(tsdn, shard);

	/* hpa_shard_do_deferred_work should not stuck in a purging loop */

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_no_min_purge_interval) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	bool deferred_work_generated = false;

	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	hpa_shard_do_deferred_work(tsdn, shard);

	/*
	 * Strict minimum purge interval is not set, we should purge as long as
	 * we have dirty pages.
	 */
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	expect_zu_eq(1, ndefer_purge_calls, "Expect purge");
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_min_purge_interval) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	bool deferred_work_generated = false;

	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	hpa_shard_do_deferred_work(tsdn, shard);

	/*
	 * We have a slab with dirty page and no active pages, but
	 * opt.min_purge_interval_ms didn't pass yet.
	 */
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	expect_zu_eq(0, ndefer_purge_calls, "Purged too early");

	/* Minumum purge interval is set to 5 seconds in options. */
	nstime_init2(&defer_curtime, 6, 0);
	hpa_shard_do_deferred_work(tsdn, shard);

	/* Now we should purge, but nothing else. */
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	expect_zu_eq(1, ndefer_purge_calls, "Expect purge");
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_timer_scale_hugify_delay) {
	test_skip_if(!hpa_supported());
	unsigned old_scale = timer_scale_get();

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	atomic_store_u(&timer_scale, 2, ATOMIC_RELAXED);
	ndefer_hugify_calls = 0;
	bool deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t   *tsdn = tsd_tsdn(tsd_fetch());
	edata_t **edatas = malloc(HUGEPAGE_PAGES * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < (int)HUGEPAGE_PAGES; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}

	/* Hugification delay is 10 seconds in options, 20 when scaled. */
	nstime_init2(&defer_curtime, 11, 0);
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, shard),
	    (uint64_t)9 * 1000 * 1000 * 1000,
	    "Time until hugify should use the scaled delay");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified before scaled delay");

	nstime_init2(&defer_curtime, 21, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_hugify_calls, "Failed to hugify");
	ndefer_hugify_calls = 0;

	atomic_store_u(&timer_scale, old_scale, ATOMIC_RELAXED);
	for (int i = 0; i < (int)HUGEPAGE_PAGES; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	ndefer_purge_calls = 0;
	ndefer_dehugify_calls = 0;
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_timer_scale_min_purge_interval) {
	test_skip_if(!hpa_supported());
	unsigned old_scale = timer_scale_get();

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	atomic_store_u(&timer_scale, 2, ATOMIC_RELAXED);
	ndefer_purge_calls = 0;
	bool deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);

	/* Minimum purge interval is 5 seconds in options, 10 when scaled. */
	nstime_init2(&defer_curtime, 6, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_purge_calls, "Purged before scaled interval");

	nstime_init2(&defer_curtime, 11, 0);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Expect purge");
	ndefer_purge_calls = 0;

	/* The next purge is one scaled interval after the last one. */
	edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, shard),
	    (uint64_t)10 * 1000 * 1000 * 1000,
	    "Time until purge should use the scaled interval");

	/* A run time change applies to the next check. */
	atomic_store_u(&timer_scale, 1, ATOMIC_RELAXED);
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, shard),
	    (uint64_t)5 * 1000 * 1000 * 1000,
	    "Time until purge should follow timer_scale changes");

	atomic_store_u(&timer_scale, old_scale, ATOMIC_RELAXED);
	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_purge) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	bool deferred_work_generated = false;

	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int) (8 * HUGEPAGE_PAGES);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate 3 hugepages out of 8. */
	for (int i = 0; i < 3 * (int)HUGEPAGE_PAGES; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	nstime_init2(&defer_curtime, 6, 0);
	hpa_shard_do_deferred_work(tsdn, shard);

	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	/*
	 * Expect only 2 purges, because opt.dirty_mult is set to 0.25 and we still
	 * have 5 active hugepages (1 / 5 = 0.2 < 0.25).
	 */
	expect_zu_eq(2, ndefer_purge_calls, "Expect purges");
	ndefer_purge_calls = 0;

	nstime_init2(&defer_curtime, 12, 0);
	hpa_shard_do_deferred_work(tsdn, shard);

	/*
	 * We are still having 5 active hugepages and now they are
	 * matching hugification criteria long enough to actually hugify them.
	 */
	expect_zu_eq(5, ndefer_hugify_calls, "Expect hugification");
	ndefer_hugify_calls = 0;
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	/*
	 * We still have completely dirty hugepage, but we are below
	 * opt.dirty_mult.
	 */
	expect_zu_eq(0, ndefer_purge_calls, "Purged too early");
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_vectorized_opt_eq_zero) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0));

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;

	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t  *tsdn = tsd_tsdn(tsd_fetch());
	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	hpa_shard_do_deferred_work(tsdn, shard);

	expect_zu_eq(0, ndefer_vec_purge_calls, "No vec purge");
	expect_zu_eq(1, ndefer_purge_calls, "Expect purge");

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_starts_huge) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !config_stats);

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;

	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init2(&defer_curtime, 100, 0);

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)(2 * HUGEPAGE_PAGES);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate 75%  */
	int pages_to_deallocate = (int)(0.75 * nallocs);
	for (int i = 0; i < pages_to_deallocate; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}

	/* The empty page meets the threshold and can be purged immediately. */
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Expected purge");

	/*
	 * We purged one hugepage, so we expect to have one non-full page and it
	 * should have half of the other dirty.
	 */
	psset_stats_t *stat = &shard->psset.stats;
	expect_zu_eq(
	    stat->empty_slabs[1].npageslabs, 0, "Expected zero huge slabs");
	expect_zu_eq(stat->empty_slabs[0].npageslabs, 1, "Expected 1 nh slab");
	expect_zu_eq(stat->full_slabs[0].npageslabs, 0, "");
	expect_zu_eq(stat->full_slabs[1].npageslabs, 0, "");
	expect_zu_eq(
	    stat->merged.ndirty, HUGEPAGE_PAGES / 2, "One HP half dirty");

	/*
	 * We now allocate one more PAGE than a half the hugepage because we
	 * want to make sure that one more hugepage is needed.
	 */
	deferred_work_generated = false;
	const size_t HALF = HUGEPAGE_PAGES / 2;
	edatas[1] = hpa_alloc(tsdn, shard, PAGE * (HALF + 1), PAGE, false,
	    false, false, &deferred_work_generated);
	expect_ptr_not_null(edatas[1], "Unexpected null edata");
	expect_false(deferred_work_generated, "No page is purgable");

	expect_zu_eq(stat->empty_slabs[1].npageslabs, 0, "");
	expect_zu_eq(stat->empty_slabs[0].npageslabs, 0, "");
	expect_zu_eq(stat->full_slabs[0].npageslabs, 0, "");
	expect_zu_eq(stat->full_slabs[1].npageslabs, 0, "");

	/*
	 * We expect that all inactive bytes on the second page are counted as
	 * dirty (this is because the page was huge and empty when we purged
	 * it, thus, it is assumed to come back as huge, thus all the bytes are
	 * counted as touched).
	 */
	expect_zu_eq(stat->merged.ndirty, 2 * HALF - 1,
	    "2nd page is huge because it was empty and huge when purged");
	expect_zu_eq(stat->merged.nactive, HALF + (HALF + 1), "1st + 2nd");

	hpa_dalloc(tsdn, shard, edatas[1], &deferred_work_generated);
	expect_true(deferred_work_generated, "");
	expect_zu_eq(stat->merged.ndirty, 3 * HALF, "1st + 2nd");

	/*
	 * Deallocate last allocation and confirm that page is empty again and
	 * can be purged.
	 */
	ndefer_purge_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "");
	expect_zu_eq(stat->merged.ndirty, HALF, "2nd cleared as it was empty");
	ndefer_purge_calls = 0;

	/* Deallocate all the rest, but leave only two active */
	for (int i = pages_to_deallocate; i < nallocs - 2; ++i) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}

	/* Confirm that we have exactly two active base pages and none dirty. */
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_true(deferred_work_generated, "Above dirty limit");
	expect_zu_eq(1, ndefer_purge_calls, "");
	expect_zu_eq(stat->merged.ndirty, 0, "Purged all");
	expect_zu_eq(stat->merged.nactive, 2, "1st only");

	ndefer_purge_calls = 0;
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_start_huge_purge_empty_only) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !config_stats);

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = HUGEPAGE;
	opts.hugify_style = hpa_hugify_style_eager;
	opts.min_purge_interval_ms = 0;

	ndefer_purge_calls = 0;
	npurge_size = 0;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 10 * 1000 * 1000);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)(2 * HUGEPAGE_PAGES);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate all from the first and one PAGE from the second HP. */
	for (int i = 0; i < nallocs / 2 + 1; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_true(deferred_work_generated, "");
	expect_zu_eq(1, ndefer_purge_calls, "Should purge, no purge interval");
	expect_zu_eq(HUGEPAGE, npurge_size, "Purge whole folio");
	expect_zu_eq(shard->psset.stats.merged.ndirty, 1, "");
	expect_zu_eq(shard->psset.stats.merged.nactive, HUGEPAGE_PAGES - 1, "");

	ndefer_purge_calls = 0;
	npurge_size = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_purge_calls, "Should not purge anything");

	/* Allocate and free 2*PAGE so that it spills into second page again */
	edatas[0] = hpa_alloc(tsdn, shard, 2 * PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	hpa_dalloc(tsdn, shard, edatas[0], &deferred_work_generated);
	expect_true(deferred_work_generated, "");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Should purge, no purge interval");
	expect_zu_eq(HUGEPAGE, npurge_size, "Purge whole folio");

	ndefer_purge_calls = 0;
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_assume_huge_purge_fully) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !config_stats);

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = PAGE;
	opts.hugification_threshold = HUGEPAGE;
	opts.min_purge_interval_ms = 0;
	opts.hugify_style = hpa_hugify_style_eager;
	opts.dirty_mult = FXP_INIT_PERCENT(1);

	ndefer_purge_calls = 0;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 10 * 1000 * 1000);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)HUGEPAGE_PAGES;
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate all */
	for (int i = 0; i < nallocs; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_true(deferred_work_generated, "");
	expect_zu_eq(1, ndefer_purge_calls, "Should purge, no purge interval");

	/* Stats should say no active */
	expect_zu_eq(shard->psset.stats.merged.nactive, 0, "");
	expect_zu_eq(
	    shard->psset.stats.empty_slabs[0].npageslabs, 1, "Non huge");
	npurge_size = 0;
	edatas[0] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edatas[0], "Unexpected null edata");
	expect_zu_eq(shard->psset.stats.merged.nactive, 1, "");
	expect_zu_eq(shard->psset.stats.slabs[1].npageslabs, 1, "Huge nonfull");
	hpa_dalloc(tsdn, shard, edatas[0], &deferred_work_generated);
	expect_true(deferred_work_generated, "");
	ndefer_purge_calls = 0;
	npurge_size = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Should purge, no purge interval");
	expect_zu_eq(HUGEPAGE, npurge_size, "Should purge full folio");

	/* Now allocate all, free 10%, alloc 5%, assert non-huge */
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	int ten_pct = nallocs / 10;
	for (int i = 0; i < ten_pct; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	ndefer_purge_calls = 0;
	npurge_size = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Should purge, no purge interval");
	expect_zu_eq(
	    ten_pct * PAGE, npurge_size, "Should purge 10 percent of pages");

	for (int i = 0; i < ten_pct / 2; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	expect_zu_eq(
	    shard->psset.stats.slabs[0].npageslabs, 1, "Nonhuge nonfull");
	expect_zu_eq(shard->psset.stats.merged.ndirty, 0, "No dirty");

	npurge_size = 0;
	ndefer_purge_calls = 0;
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_eager_with_purge_threshold) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0));

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	const size_t     THRESHOLD = 10;
	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = THRESHOLD * PAGE;
	opts.hugify_style = hpa_hugify_style_eager;
	opts.dirty_mult = FXP_INIT_PERCENT(0);

	ndefer_purge_calls = 0;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 10 * 1000 * 1000);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)HUGEPAGE_PAGES;
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate less then threshold PAGEs. */
	for (size_t i = 0; i < THRESHOLD - 1; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_false(deferred_work_generated, "No page is purgable");
	expect_zu_eq(0, ndefer_purge_calls, "Should not purge yet");
	/* Deallocate one more page to meet the threshold */
	hpa_dalloc(tsdn, shard, edatas[THRESHOLD - 1], &deferred_work_generated);
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(1, ndefer_purge_calls, "Should purge");
	expect_zu_eq(shard->psset.stats.merged.ndirty, 0, "");

	/* A partial purge leaves a nonhuge pageslab that ignores the threshold. */
	hpdata_t *ps = edata_ps_get(edatas[THRESHOLD]);
	expect_false(hpdata_huge_get(ps), "Partial purge should dehugify the pageslab");
	ndefer_purge_calls = 0;
	hpa_dalloc(tsdn, shard, edatas[THRESHOLD], &deferred_work_generated);
	expect_true(hpdata_purge_allowed_get(ps),
	    "Nonhuge pageslab should be purgable below the threshold");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 0, "Should respect the purge interval");
	nstime_iadd(&defer_curtime, opts.min_purge_interval_ms * KQU(1000000));
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 1, "Expected another purge");
	expect_zu_eq(npurge_size, PAGE, "Should purge the single dirty page");
	expect_zu_eq(hpdata_ndirty_get(ps), 0, "Dirty page should be reclaimed");

	ndefer_purge_calls = 0;
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_nonhuge_purge_threshold) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0));

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.purge_threshold = HUGEPAGE;
	opts.min_purge_interval_ms = 0;

	ndefer_purge_calls = 0;
	npurge_size = 0;
	nstime_init_zero(&defer_curtime);
	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	bool deferred_work_generated = false;
	edata_t *edatas[5];
	for (size_t i = 0; i < 5; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		assert_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	hpdata_t *ps = edata_ps_get(edatas[0]);
	expect_false(hpdata_huge_get(ps), "Expected a nonhuge pageslab");
	expect_false(hpdata_purge_allowed_get(ps), "No dirty pages to purge");
	expect_zu_eq(hpdata_nretained_get(ps), HUGEPAGE_PAGES - 5,
	    "Most of the pageslab should be untouched");

	/*
	 * One dirty page equals 25% of the four active pages.  Purging requires
	 * exceeding that budget.
	 */
	hpa_dalloc(tsdn, shard, edatas[0], &deferred_work_generated);
	expect_false(deferred_work_generated, "Dirty budget is not exceeded");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 0, "Should respect dirty_mult");

	hpa_dalloc(tsdn, shard, edatas[1], &deferred_work_generated);
	expect_true(deferred_work_generated, "Dirty budget is exceeded");
	expect_true(hpdata_purge_allowed_get(ps),
	    "Nonhuge pageslab should ignore the purge threshold");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 1, "Expected a purge below the threshold");
	expect_zu_eq(npurge_size, 2 * PAGE, "Only dirty pages should be purged");
	expect_zu_eq(hpdata_ndirty_get(ps), 0, "Dirty pages should be reclaimed");
	expect_zu_eq(hpdata_nactive_get(ps), 3, "Active pages should be preserved");
	expect_false(hpdata_purge_allowed_get(ps), "No dirty pages remain");

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_nonhuge_purge_hugify) {
	/* HUGEPAGE - PAGE is not a valid request with large size classes. */
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !sz_large_size_classes_disabled());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.purge_threshold = HUGEPAGE;
	opts.hugification_threshold = HUGEPAGE - PAGE;
	opts.hugify_delay_ms = 1000;
	opts.dirty_mult = FXP_INIT_PERCENT(0);
	opts.min_purge_interval_ms = 0;

	ndefer_hugify_calls = 0;
	ndefer_purge_calls = 0;
	nstime_init_zero(&defer_curtime);
	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	bool deferred_work_generated = false;
	/* Fill one nonhuge pageslab to make it a hugification candidate. */
	edata_t *first = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
	    false, false, &deferred_work_generated);
	edata_t *rest = hpa_alloc(tsdn, shard, HUGEPAGE - PAGE, PAGE, false,
	    false, false, &deferred_work_generated);
	assert_ptr_not_null(first, "Unexpected null edata");
	assert_ptr_not_null(rest, "Unexpected null edata");
	hpdata_t *ps = edata_ps_get(rest);
	assert_ptr_eq(edata_ps_get(first), ps, "Allocations should share a pageslab");
	expect_true(hpdata_hugify_allowed_get(ps), "Expected a hugification candidate");

	/* Purge one dirty page before hugification; the slab stays dense enough. */
	nstime_iadd(&defer_curtime, 500 * KQU(1000000));
	hpa_dalloc(tsdn, shard, first, &deferred_work_generated);
	nstime_iadd(&defer_curtime, 100 * KQU(1000000));
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 1, "Should purge before hugifying");
	expect_zu_eq(hpdata_nactive_get(ps), HUGEPAGE_PAGES - 1,
	    "Purging should preserve active pages");
	expect_zu_eq(hpdata_ndirty_get(ps), 0, "Dirty pages should be reclaimed");
	expect_true(hpdata_hugify_allowed_get(ps),
	    "Pageslab should remain a hugification candidate");
	nstime_t time_hugify_allowed = hpdata_time_hugify_allowed(ps);
	expect_u64_eq(nstime_ns(&time_hugify_allowed), nstime_ns(&defer_curtime),
	    "Purging should restart the hugification delay");
	expect_zu_eq(ndefer_hugify_calls, 0, "Hugification should remain delayed");

	/*
	 * Reuse the purged page halfway through the delay so hugification
	 * fits the zero dirty budget.  The pageslab stayed eligible, so
	 * this allocation should not restart the delay.
	 */
	nstime_iadd(&defer_curtime, 500 * KQU(1000000));
	first = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
	    false, false, &deferred_work_generated);
	assert_ptr_not_null(first, "Unexpected null edata");
	assert_ptr_eq(edata_ps_get(first), ps, "Should reuse the same pageslab");
	nstime_iadd(&defer_curtime, 499 * KQU(1000000));
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 0, "Should respect the hugification delay");
	nstime_iadd(&defer_curtime, KQU(1000000));
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 1, "Reused pageslab should hugify");
	expect_true(hpdata_huge_get(ps), "Expected a hugified pageslab");

	/* The same free is now protected by the huge pageslab's purge threshold. */
	hpa_dalloc(tsdn, shard, first, &deferred_work_generated);
	expect_false(hpdata_purge_allowed_get(ps),
	    "Hugified pageslab should respect the purge threshold");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_purge_calls, 1, "Should preserve the hugified pageslab");

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_purge_without_deferral) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = false;
	opts.min_purge_interval_ms = 0;

	ndefer_purge_calls = 0;
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	hpa_shard_t *shard = create_test_data(&hooks, &opts);

	bool deferred_work_generated = false;

	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);

	/*
	 * Deferral is not allowed, so hpa_dalloc must have purged the dirty
	 * page synchronously, without any explicit deferred-work call.
	 */
	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	expect_zu_eq(1, ndefer_purge_calls, "Expected synchronous purge");
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_deferred_until_time) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0));

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = PAGE;
	opts.hugification_threshold = HUGEPAGE / 2;
	opts.dirty_mult = FXP_INIT_PERCENT(10);
	opts.hugify_style = hpa_hugify_style_none;
	opts.min_purge_interval_ms = 500;
	opts.hugify_delay_ms = 3000;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	/* Current time = 10ms */
	nstime_init(&defer_curtime, 10 * 1000 * 1000);

	/* Allocate one huge page */
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)HUGEPAGE_PAGES;
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	ndefer_purge_calls = 0;
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/* Deallocate 25% */
	for (int i = 0; i < nallocs / 4; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	expect_true(deferred_work_generated, "We should hugify and purge");

	/* Current time = 300ms, before the 500ms purge interval. */
	nstime_init(&defer_curtime, 300UL * 1000 * 1000);
	for (int i = nallocs / 4; i < nallocs; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	expect_true(deferred_work_generated, "Purge work generated");
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_purge_calls, "Purge interval has not elapsed");

	/* Current time = 900ms. */
	nstime_init(&defer_curtime, 900UL * 1000 * 1000);
	uint64_t until_ns = hpa_time_until_deferred_work(tsdn, shard);
	expect_u64_eq(until_ns, DEFERRED_WORK_MIN,
	    "First pass did not happen");

	/* Fake that first pass happened more than min_purge_interval_ago */
	nstime_init(&shard->last_purge, 350UL * 1000 * 1000);
	shard->stats.npurge_passes = 1;
	until_ns = hpa_time_until_deferred_work(tsdn, shard);
	expect_u64_eq(until_ns, DEFERRED_WORK_MIN,
	    "No need to heck anything it is more than interval");

	nstime_init(&shard->last_purge, 900UL * 1000 * 1000);
	nstime_init(&defer_curtime, 1000UL * 1000 * 1000);
	/* Next purge expected at 900ms + min_purge_interval = 1400ms */
	uint64_t expected_ms = 1400 - 1000;
	until_ns = hpa_time_until_deferred_work(tsdn, shard);
	expect_u64_eq(expected_ms, until_ns / (1000 * 1000), "Next in 400ms");
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

TEST_BEGIN(test_eager_no_hugify_on_threshold) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !config_stats);

	hpa_hooks_t hooks;
	hooks.map = &defer_test_map;
	hooks.unmap = &defer_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.hugify = &defer_test_hugify;
	hooks.dehugify = &defer_test_dehugify;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	hooks.vectorized_purge = &defer_vectorized_purge;

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = PAGE;
	opts.hugification_threshold = HUGEPAGE * 0.9;
	opts.dirty_mult = FXP_INIT_PERCENT(10);
	opts.hugify_style = hpa_hugify_style_eager;
	opts.min_purge_interval_ms = 0;
	opts.hugify_delay_ms = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	/* Current time = 10ms */
	nstime_init(&defer_curtime, 10 * 1000 * 1000);

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	/* First allocation makes the page huge */
	const int nallocs = (int)HUGEPAGE_PAGES;
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	ndefer_purge_calls = 0;
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	ndefer_hugify_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 0, "No hugify needed - eager");
	expect_zu_eq(shard->psset.stats.full_slabs[1].npageslabs, 1,
	    "Page should be full-huge");

	/* Deallocate 25% */
	for (int i = 0; i < nallocs / 4; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	expect_true(deferred_work_generated, "purge is needed");
	ndefer_purge_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 0, "No hugify needed - eager");
	expect_zu_eq(ndefer_purge_calls, 1, "Purge should have happened");

	/* Allocate 20% again, so that we are above hugification threshold */
	ndefer_purge_calls = 0;
	nstime_iadd(&defer_curtime, 800UL * 1000 * 1000);
	for (int i = 0; i < nallocs / 4 - 1; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false,
		    false, false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(0, ndefer_purge_calls, "no purging needed");
	expect_zu_eq(ndefer_hugify_calls, 0, "no hugify - eager");
	destroy_test_data(shard);
	free(edatas);
}
TEST_END

static void
check_hpa_hugify_style_none(bool force_thp_always, bool expect_huge) {
	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.deferral_allowed = true;
	opts.purge_threshold = PAGE;
	opts.hugification_threshold = HUGEPAGE * 0.25;
	opts.dirty_mult = FXP_INIT_PERCENT(10);
	opts.hugify_style = hpa_hugify_style_none;
	opts.min_purge_interval_ms = 0;
	opts.hugify_delay_ms = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	/* Current time = 10ms */
	nstime_init(&defer_curtime, 10 * 1000 * 1000);

	system_thp_mode_t old_mode = init_system_thp_mode;
	if (force_thp_always) {
		init_system_thp_mode = system_thp_mode_always;
	}

	tsdn_t   *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)HUGEPAGE_PAGES;
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	ndefer_purge_calls = 0;
	for (int i = 0; i < nallocs / 2; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	hpdata_t *ps = psset_pick_alloc(&shard->psset, PAGE);
	assert_ptr_not_null(ps, "Unexpected null page");
	expect_b_eq(hpdata_huge_get(ps), expect_huge,
	    "Unexpected initial huge state for hugify_style=none");

	ndefer_purge_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 0, "style=none, no syscall");
	if (expect_huge) {
		expect_zu_eq(ndefer_dehugify_calls, 0, "style=none, no syscall");
		expect_zu_eq(ndefer_purge_calls, 1, "purge should happen");
	} else {
		ps = psset_pick_alloc(&shard->psset, PAGE);
		expect_ptr_not_null(ps, "Unexpected null page");
		expect_false(hpdata_huge_get(ps),
		    "style=none, thp=madvise, should be non-huge");
	}

	destroy_test_data(shard);
	free(edatas);
	if (force_thp_always) {
		init_system_thp_mode = old_mode;
	}
}

TEST_BEGIN(test_hpa_hugify_style_none_huge_no_syscall) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0));
	check_hpa_hugify_style_none(
	    /* force_thp_always */ false, /* expect_huge */ false);
}
TEST_END

TEST_BEGIN(test_hpa_hugify_style_none_huge_no_syscall_thp_always) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !opt_experimental_hpa_start_huge_if_thp_always);
	check_hpa_hugify_style_none(
	    /* force_thp_always */ true, /* expect_huge */ true);
}
TEST_END

TEST_BEGIN(test_experimental_hpa_enforce_hugify) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch != 0)
	    || !config_stats || !opt_experimental_hpa_enforce_hugify);

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	/* Use eager so hugify would normally not be made on threshold */
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.hugify_style = hpa_hugify_style_eager;
	opts.deferral_allowed = true;
	opts.hugify_delay_ms = 0;
	opts.min_purge_interval_ms = 0;
	opts.hugification_threshold = 0.9 * HUGEPAGE;

	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	ndefer_purge_calls = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init2(&defer_curtime, 100, 0);

	tsdn_t   *tsdn = tsd_tsdn(tsd_fetch());
	const int nallocs = (int)(HUGEPAGE_PAGES * 95 / 100);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}

	ndefer_hugify_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 0, "Page was already huge");

	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;
	ndefer_purge_calls = 0;

	/* Deallocate half to trigger purge */
	for (int i = 0; i < nallocs / 2; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}

	hpa_shard_do_deferred_work(tsdn, shard);
	/*
	 * Enforce hugify should have triggered dehugify syscall during purge
	 * when the page is huge and not empty.
	 */
	expect_zu_ge(ndefer_dehugify_calls, 1,
	    "Should have triggered dehugify syscall with eager style");

	for (int i = 0; i < nallocs / 2; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	ndefer_hugify_calls = 0;
	hpa_shard_do_deferred_work(tsdn, shard);
	expect_zu_eq(ndefer_hugify_calls, 1, "");

	destroy_test_data(shard);
	free(edatas);
}
TEST_END

static void
expect_boundaries(hpa_shard_t *shard, edata_t *edata, size_t old_size) {
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	void   *head = edata_base_get(edata);
	void   *old_last = (byte_t *)head + old_size - PAGE;
	expect_ptr_eq(edata, emap_edata_lookup(tsdn, shard->emap, head),
	    "Head mapping lost");
	expect_ptr_eq(edata,
	    emap_edata_lookup(tsdn, shard->emap, edata_last_get(edata)),
	    "End mapping not moved");
	expect_ptr_null(emap_edata_lookup(tsdn, shard->emap, old_last),
	    "Stale end mapping");
}

TEST_BEGIN(test_expand_shrink) {
	test_skip_if(!hpa_supported());

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;

	/* Keep released pages dirty so that they can be counted. */
	opts.dirty_mult = (fxp_t)-1;

	hpa_shard_t *shard = create_test_data(&hpa_hooks_default, &opts);
	tsdn_t      *tsdn = tsd_tsdn(tsd_fetch());
	bool         deferred_work_generated = false;

	edata_t *a = hpa_alloc(tsdn, shard, 4 * PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	assert_ptr_not_null(a, "Unexpected alloc failure");

	/* Simple successful expansion. */
	expect_false(hpa_expand(tsdn, shard, a, 4 * PAGE, 8 * PAGE, false,
	                 &deferred_work_generated),
	    "Expand into free pages failed");
	expect_boundaries(shard, a, 4 * PAGE);
	expect_zu_eq(8, psset_nactive(&shard->psset), "Wrong nactive");

	/* Reject expansion over an active neighbor. */
	edata_t *b = hpa_alloc(tsdn, shard, 4 * PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	assert_ptr_not_null(b, "Unexpected alloc failure");
	expect_ptr_eq(
	    edata_past_get(a), edata_base_get(b), "Unexpected placement");
	expect_true(hpa_expand(tsdn, shard, a, 8 * PAGE, 12 * PAGE, false,
	                &deferred_work_generated),
	    "Expand over an active neighbor succeeded unexpectedly");
	expect_zu_eq(8 * PAGE, edata_size_get(a), "Failed expand changed size");

	/*
	 * Shrinking releases the tail as dirty pages; growing reuses them
	 * again.
	 */
	hpa_shrink(
	    tsdn, shard, a, 8 * PAGE, 2 * PAGE, &deferred_work_generated);
	expect_boundaries(shard, a, 8 * PAGE);
	expect_zu_eq(6, psset_nactive(&shard->psset), "Wrong nactive");
	expect_zu_eq(6, psset_ndirty(&shard->psset), "Wrong ndirty");
	expect_false(hpa_expand(tsdn, shard, a, 2 * PAGE, 8 * PAGE, false,
	                 &deferred_work_generated),
	    "Expand into dirty pages failed");
	expect_zu_eq(12, psset_nactive(&shard->psset), "Wrong nactive");
	expect_zu_eq(0, psset_ndirty(&shard->psset), "Wrong ndirty");

	hpa_dalloc(tsdn, shard, a, &deferred_work_generated);
	hpa_dalloc(tsdn, shard, b, &deferred_work_generated);
	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_expand_shrink_edges) {
	test_skip_if(!hpa_supported());

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	hpa_shard_t     *shard = create_test_data(&hpa_hooks_default, &opts);
	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	bool             deferred_work_generated = false;

	edata_t *a = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	assert_ptr_not_null(a, "Unexpected alloc failure");
	void *base = edata_base_get(a);

	expect_true(hpa_expand(tsdn, shard, a, PAGE, 4 * PAGE, /* zero */ true,
	                &deferred_work_generated),
	    "Zeroed expand succeeded");
	shard->opts.slab_max_alloc = 2 * PAGE;
	expect_true(hpa_expand(tsdn, shard, a, PAGE, 4 * PAGE, false,
	                &deferred_work_generated),
	    "Expand past slab_max_alloc succeeded");
	shard->opts.slab_max_alloc = opts.slab_max_alloc;

	/* A purge disallows allocation from the pageslab, and so growth. */
	hpdata_alloc_allowed_set(edata_ps_get(a), false);
	expect_true(hpa_expand(tsdn, shard, a, PAGE, 4 * PAGE, false,
	                &deferred_work_generated),
	    "Expand during purge succeeded");
	hpdata_alloc_allowed_set(edata_ps_get(a), true);

	/* The page after a is free but a later one is not. */
	edata_t *b = hpa_alloc(tsdn, shard, 2 * PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	edata_t *c = hpa_alloc(tsdn, shard, 2 * PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	assert_ptr_not_null(b, "Unexpected alloc failure");
	assert_ptr_not_null(c, "Unexpected alloc failure");
	expect_ptr_eq(
	    edata_past_get(b), edata_base_get(c), "Unexpected placement");
	hpa_dalloc(tsdn, shard, b, &deferred_work_generated);
	expect_true(hpa_expand(tsdn, shard, a, PAGE, 4 * PAGE, false,
	                &deferred_work_generated),
	    "Expand over a live extent succeeded");
	expect_zu_eq(PAGE, edata_size_get(a), "Failed expand changed size");
	hpa_dalloc(tsdn, shard, c, &deferred_work_generated);

	/* Extents grow up to the end of the hugepage, but not past it. */
	expect_false(hpa_expand(tsdn, shard, a, PAGE, HUGEPAGE - 4 * PAGE,
	                 false, &deferred_work_generated),
	    "Unexpected expand failure");
	edata_t *last = hpa_alloc(tsdn, shard, 4 * PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	assert_ptr_not_null(last, "Unexpected alloc failure");
	expect_ptr_eq(edata_past_get(last), (byte_t *)base + HUGEPAGE,
	    "Unexpected placement");
	expect_true(hpa_expand(tsdn, shard, last, 4 * PAGE, 8 * PAGE, false,
	                &deferred_work_generated),
	    "Expand across the hugepage boundary succeeded");
	hpa_dalloc(tsdn, shard, last, &deferred_work_generated);
	expect_false(hpa_expand(tsdn, shard, a, HUGEPAGE - 4 * PAGE, HUGEPAGE,
	                 false, &deferred_work_generated),
	    "Expand to the hugepage end failed");
	expect_zu_eq(
	    HUGEPAGE_PAGES, psset_nactive(&shard->psset), "Wrong nactive");
	hpa_shrink(tsdn, shard, a, HUGEPAGE, PAGE, &deferred_work_generated);
	expect_zu_eq(1, psset_nactive(&shard->psset), "Wrong nactive");

	hpa_dalloc(tsdn, shard, a, &deferred_work_generated);
	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_expand_blocked_by_sec) {
	test_skip_if(!hpa_supported());

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	sec_opts_t       sec_opts = {1, 8 * PAGE, 64 * PAGE, false};
	hpa_shard_t     *shard = create_test_data_with_sec(
            &hpa_hooks_default, &opts, &sec_opts);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	bool    deferred_work_generated = false;

	/* A SEC miss caches the rest of its batch right after a. */
	edata_t *a = hpa_alloc(tsdn, shard, 2 * PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	assert_ptr_not_null(a, "Unexpected alloc failure");
	expect_true(hpa_expand(tsdn, shard, a, 2 * PAGE, 4 * PAGE, false,
	                &deferred_work_generated),
	    "Expand over a SEC-cached extent succeeded");
	hpa_shard_flush(tsdn, shard);
	expect_false(hpa_expand(tsdn, shard, a, 2 * PAGE, 4 * PAGE, false,
	                 &deferred_work_generated),
	    "Expand after flushing the SEC failed");

	hpa_dalloc(tsdn, shard, a, &deferred_work_generated);
	hpa_shard_flush(tsdn, shard);
	destroy_test_data(shard);
}
TEST_END

static bool   emap_oom_test_fail = false;
static size_t emap_oom_unmap_calls = 0;
static size_t emap_oom_last_unmap_size = 0;

static void *
emap_oom_base_alloc(extent_hooks_t *extent_hooks, void *new_addr, size_t size,
    size_t alignment, bool *zero, bool *commit, unsigned arena_ind) {
	if (emap_oom_test_fail) {
		return NULL;
	}
	return ehooks_default_extent_hooks.alloc(
	    extent_hooks, new_addr, size, alignment, zero, commit, arena_ind);
}

static void
emap_oom_test_unmap(void *ptr, size_t size) {
	emap_oom_unmap_calls++;
	emap_oom_last_unmap_size = size;
	(void)ptr;
}

TEST_BEGIN(test_emap_oom_on_grow) {
	test_skip_if(!hpa_supported());
	test_skip_if(RTREE_HEIGHT == 1);

	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());
	base_t *base = base_new(TSDN_NULL, SHARD_IND,
	    &ehooks_default_extent_hooks, /* metadata_use_hooks */ true);
	assert_ptr_not_null(base, "");

	extent_hooks_t emap_hooks = ehooks_default_extent_hooks;
	emap_hooks.alloc = emap_oom_base_alloc;
	emap_oom_test_fail = false;
	base_t *emap_base = base_new(TSDN_NULL, SHARD_IND, &emap_hooks,
	    /* metadata_use_hooks */ true);
	assert_ptr_not_null(emap_base, "");

	emap_t *emap = calloc(1, sizeof(*emap));
	assert_ptr_not_null(emap, "");
	assert_false(emap_init(emap, emap_base, /* zeroed */ true), "");

	edata_cache_t edata_cache;
	assert_false(edata_cache_init(&edata_cache, base), "");

	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.map = &defer_test_map;
	hooks.unmap = &emap_oom_test_unmap;
	hooks.purge = &defer_test_purge;
	hooks.curtime = &defer_test_curtime;
	hooks.ms_since = &defer_test_ms_since;
	nstime_init(&defer_curtime, 0);

	hpa_central_t central;
	assert_false(hpa_central_init(&central, base, &hooks), "");

	hpa_shard_t     *shard = calloc(1, sizeof(*shard));
	assert_ptr_not_null(shard, "");
	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	sec_opts_t       sec_opts = {0};
	assert_false(hpa_shard_init(tsdn, shard, &central, emap, base,
	    &edata_cache, SHARD_IND, &opts, &sec_opts), "");

	/* Exhaust emap_base so emap_ensure_mapped() fails during grow. */
	emap_oom_test_fail = true;
	while (base_alloc(tsdn, emap_base, CACHELINE, CACHELINE) != NULL) {
	}
	emap_oom_unmap_calls = 0;
	emap_oom_last_unmap_size = 0;

	bool     deferred_work_generated = false;
	edata_t *edata = hpa_alloc(
	    tsdn, shard, PAGE, PAGE, false, false, false, &deferred_work_generated);
	expect_ptr_null(edata, "Alloc should fail when emap leaf allocation OOMs");
	expect_zu_eq(emap_oom_unmap_calls, 1,
	    "Rejected pageslab should be unmapped on emap OOM");
	expect_zu_eq(emap_oom_last_unmap_size, HUGEPAGE, "");

	expect_zu_eq(psset_npageslabs(&shard->psset), 0,
	    "Rejected pageslab must not be inserted into psset");
	expect_zu_eq(psset_nactive(&shard->psset), 0, "");
	expect_zu_eq(psset_ndirty(&shard->psset), 0, "");

	/* Once emap allocation recovers, subsequent alloc and teardown work. */
	emap_oom_test_fail = false;
	edata = hpa_alloc(
	    tsdn, shard, PAGE, PAGE, false, false, false, &deferred_work_generated);
	assert_ptr_not_null(edata, "Alloc should succeed after emap OOM recovers");
	emap_full_alloc_ctx_t alloc_ctx = {0};
	expect_false(emap_full_alloc_ctx_try_lookup(
	                 tsdn, emap, edata_base_get(edata), &alloc_ctx),
	    "Allocated extent should be mapped in emap");
	expect_ptr_eq(alloc_ctx.edata, edata,
	    "Mapped edata should match allocated extent");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	hpa_shard_destroy(tsdn, shard);

	base_delete(TSDN_NULL, emap_base);
	base_delete(TSDN_NULL, base);
	rtree_ctx_data_init(tsd_rtree_ctx(tsd_fetch()));
	free(shard);
	free(emap);
}
TEST_END

TEST_BEGIN(test_hpa_sec) {
	test_skip_if(!hpa_supported());

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	hpa_shard_opts_t opts = test_hpa_shard_opts_aggressive();
	opts.dirty_mult = FXP_INIT_PERCENT(10);
	opts.purge_threshold = PAGE;
	opts.hugify_style = hpa_hugify_style_lazy;

	enum { NALLOCS = 8 };
	sec_opts_t sec_opts = {0};
	sec_opts.nshards = 1;
	sec_opts.max_alloc = 2 * PAGE;
	sec_opts.max_bytes = NALLOCS * PAGE;

	hpa_shard_t *shard = create_test_data_with_sec(&hooks, &opts, &sec_opts);
	bool         deferred_work_generated = false;
	tsdn_t      *tsdn = tsd_tsdn(tsd_fetch());
	size_t       min_nallocs, target_nallocs;
	sec_calc_nallocs_for_size(
	    &shard->sec, PAGE, &min_nallocs, &target_nallocs);

	/* alloc 1 PAGE, confirm sec has fill_extra bytes. */
	edata_t *edata1 = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata1, "Unexpected null edata");
	hpa_shard_stats_t hpa_stats;
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(hpa_stats.psset_stats.merged.nactive, target_nallocs, "");
	expect_zu_eq(hpa_stats.secstats.bytes, (target_nallocs - 1) * PAGE,
	    "sec should have extra pages");
	expect_u64_eq(
	    hpa_stats.nonderived_stats.hpa_alloc_extents[target_nallocs],
	    (uint64_t)1, "");

	/* Alloc/dealloc NALLOCS times and confirm extents are in sec. */
	edata_t *edatas[NALLOCS];
	size_t   expected_nactive = NALLOCS + target_nallocs;
	for (int i = 0; i < NALLOCS; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(
	    hpa_stats.psset_stats.merged.nactive, expected_nactive, "");
	expect_zu_eq(hpa_stats.secstats.bytes, (target_nallocs - 1) * PAGE,
	    "multiple refills (every target_nallocs allocations)");
	const uint64_t expected_nsuccesses =
	    (uint64_t)((NALLOCS + 1 + target_nallocs - 1) / target_nallocs);
	expect_u64_eq(
	    hpa_stats.nonderived_stats.hpa_alloc_extents[target_nallocs],
	    expected_nsuccesses, "");

	for (int i = 0; i < NALLOCS - 1; i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(
	    hpa_stats.psset_stats.merged.nactive, expected_nactive, "");
	expect_zu_eq(
	    hpa_stats.secstats.bytes, sec_opts.max_bytes, "sec should be full");

	/* This one should flush 1 + 0.25 * NALLOCS extents. */
	const size_t flushed_extents = 1 + NALLOCS / 4;
	const size_t expected_nactive_minus_flushed = expected_nactive
	    - flushed_extents;
	hpa_dalloc(tsdn, shard, edatas[NALLOCS - 1], &deferred_work_generated);
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(hpa_stats.psset_stats.merged.nactive,
	    expected_nactive_minus_flushed, "");
	expect_zu_eq(hpa_stats.psset_stats.merged.ndirty, flushed_extents, "");
	expect_zu_eq(hpa_stats.secstats.bytes, 0.75 * sec_opts.max_bytes,
	    "sec should be full");

	/* Next allocation should come from SEC and not increase active. */
	edata_t *edata2 = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
	    false, &deferred_work_generated);
	expect_ptr_not_null(edata2, "Unexpected null edata");
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(hpa_stats.psset_stats.merged.nactive,
	    expected_nactive_minus_flushed, "");
	expect_zu_eq(hpa_stats.secstats.bytes, 0.75 * sec_opts.max_bytes - PAGE,
	    "sec should have max_bytes minus one page that just came from it");

	/* Return this one and confirm it stays in the cache. */
	hpa_dalloc(tsdn, shard, edata2, &deferred_work_generated);
	memset(&hpa_stats, 0, sizeof(hpa_shard_stats_t));
	hpa_shard_stats_merge(tsdn, shard, &hpa_stats);
	expect_zu_eq(hpa_stats.psset_stats.merged.nactive,
	    expected_nactive_minus_flushed, "");
	expect_zu_eq(hpa_stats.psset_stats.merged.ndirty, flushed_extents, "");
	expect_zu_eq(hpa_stats.secstats.bytes, 0.75 * sec_opts.max_bytes, "");

	destroy_test_data(shard);
}
TEST_END

TEST_BEGIN(test_vectorized_failure_fallback) {
	test_skip_if(!hpa_supported() || (opt_process_madvise_max_batch == 0));

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);
	hooks.vectorized_purge = &defer_vectorized_purge_fail;
	defer_vec_purge_didfail = false;
	ndefer_purge_calls = 0;

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t  *tsdn = tsd_tsdn(tsd_fetch());
	edata_t *edata = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false, false,
	    &deferred_work_generated);
	expect_ptr_not_null(edata, "Unexpected null edata");
	hpa_dalloc(tsdn, shard, edata, &deferred_work_generated);
	hpa_shard_do_deferred_work(tsdn, shard);

	expect_true(defer_vec_purge_didfail, "Expect vec purge fail");
	expect_zu_eq(1, ndefer_purge_calls, "Expect non-vec purge");
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
}
TEST_END

static void
check_vectorized_purge_batching(
    size_t expected_vec_purges, bool expect_no_hugify_change) {
	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;
	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	const int nallocs = (int)(8 * HUGEPAGE_PAGES);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	/*
	 * Deallocate almost 3 hugepages out of 8, leaving the 2nd and 4th PAGE
	 * in the first 3 hugepages to force 3 dirty contiguous segments each.
	 */
	for (int i = 0; i < 3 * (int)HUGEPAGE_PAGES; i++) {
		int j = i % HUGEPAGE_PAGES;
		if (j != 1 && j != 3) {
			hpa_dalloc(
			    tsdn, shard, edatas[i], &deferred_work_generated);
		}
	}

	hpa_shard_do_deferred_work(tsdn, shard);

	if (expect_no_hugify_change) {
		expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
		expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");
	}
	expect_zu_eq(expected_vec_purges, ndefer_vec_purge_calls,
	    "Unexpected vectorized purge count");
	expect_zu_eq(expected_vec_purges, ndefer_purge_calls,
	    "Expect no non-vec purge");
	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;

	destroy_test_data(shard);
	free(edatas);
}

TEST_BEGIN(test_more_regions_purged_from_one_page) {
	test_skip_if(!hpa_supported() || opt_process_madvise_max_batch != 2
	    || HUGEPAGE_PAGES <= 4);
	/*
	 * We purge from 2 huge pages, each with 3 dirty contiguous segments.
	 * For opt_process_madvise_max_batch = 2, that is 2 calls for the first
	 * page and 2 calls for the second, since we do not hold the lock on the
	 * second page while the batch of size 2 is already filled.
	 */
	check_vectorized_purge_batching(
	    /* expected_vec_purges */ 4, /* expect_no_hugify_change */ true);
}
TEST_END

TEST_BEGIN(test_vectorized_purge) {
	test_skip_if(!hpa_supported() || opt_process_madvise_max_batch != 64
	    || HUGEPAGE_PAGES <= 4);
	/*
	 * We purge from 2 huge pages, each with 3 dirty contiguous segments.
	 * For opt_process_madvise_max_batch = 64, that is a single call.
	 */
	check_vectorized_purge_batching(
	    /* expected_vec_purges */ 1, /* expect_no_hugify_change */ false);
}
TEST_END

TEST_BEGIN(test_purge_more_than_one_batch_pages) {
	test_skip_if(!hpa_supported()
	    || (opt_process_madvise_max_batch < HPA_PURGE_BATCH_MAX)
	    || HUGEPAGE_PAGES <= 4);

	hpa_hooks_t hooks;
	hpa_test_hooks_defer_init(&hooks);

	hpa_shard_opts_t opts = test_hpa_shard_opts_default;
	opts.deferral_allowed = true;
	opts.min_purge_interval_ms = 0;
	opts.dirty_mult = FXP_INIT_PERCENT(1);
	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;
	ndefer_hugify_calls = 0;
	ndefer_dehugify_calls = 0;

	hpa_shard_t *shard = create_test_data(&hooks, &opts);
	bool         deferred_work_generated = false;
	nstime_init(&defer_curtime, 0);
	tsdn_t *tsdn = tsd_tsdn(tsd_fetch());

	const int nallocs = (int)(HPA_PURGE_BATCH_MAX * 3 * HUGEPAGE_PAGES);
	edata_t **edatas = malloc(nallocs * sizeof(edata_t *));
	assert_ptr_not_null(edatas, "Unexpected malloc failure");
	for (int i = 0; i < nallocs; i++) {
		edatas[i] = hpa_alloc(tsdn, shard, PAGE, PAGE, false, false,
		    false, &deferred_work_generated);
		expect_ptr_not_null(edatas[i], "Unexpected null edata");
	}
	for (int i = 0; i < HPA_PURGE_BATCH_MAX * 2 * (int)HUGEPAGE_PAGES;
	    i++) {
		hpa_dalloc(tsdn, shard, edatas[i], &deferred_work_generated);
	}

	hpa_shard_do_deferred_work(tsdn, shard);

	expect_zu_eq(0, ndefer_hugify_calls, "Hugified too early");
	expect_zu_eq(0, ndefer_dehugify_calls, "Dehugified too early");

	/*
	 * With page batch size HPA_PURGE_BATCH_MAX, we have
	 * HPA_PURGE_BATCH_MAX active pageslabs and 2 * HPA_PURGE_BATCH_MAX
	 * dirty ones; reaching 1% max dirty requires two batches.
	 */
	expect_zu_eq(2, ndefer_vec_purge_calls, "Expect purge");
	expect_zu_eq(2, ndefer_purge_calls, "Expect no non-vec purge");
	ndefer_vec_purge_calls = 0;
	ndefer_purge_calls = 0;

	destroy_test_data(shard);
	free(edatas);
}
TEST_END

static bool
hpa_vec_purge_supported(void) {
	return hpa_supported() && PROCESS_MADVISE_MAX_BATCH_LIMIT >= 2;
}

static bool
hpa_vec_purge_large_supported(void) {
	return hpa_supported() && PROCESS_MADVISE_MAX_BATCH_LIMIT >= 64;
}

static test_status_t
run_hpa_default(void) {
	return test_no_reentrancy(test_alloc_max, test_stress,
	    test_sec_trim_disabled, test_sec_trim_before_purge, test_defer_time,
	    test_purge_no_infinite_loop, test_no_min_purge_interval,
	    test_min_purge_interval, test_timer_scale_hugify_delay,
	    test_timer_scale_min_purge_interval, test_purge,
	    test_vectorized_opt_eq_zero, test_starts_huge,
	    test_start_huge_purge_empty_only, test_assume_huge_purge_fully,
	    test_eager_with_purge_threshold, test_nonhuge_purge_threshold,
	    test_nonhuge_purge_hugify, test_purge_without_deferral,
	    test_deferred_until_time, test_eager_no_hugify_on_threshold,
	    test_hpa_hugify_style_none_huge_no_syscall, test_expand_shrink,
	    test_expand_shrink_edges, test_expand_blocked_by_sec,
	    test_emap_oom_on_grow, test_hpa_sec);
}

static test_status_t
run_hpa_thp_always(void) {
	return test_no_reentrancy(
	    test_hpa_hugify_style_none_huge_no_syscall_thp_always);
}

static test_status_t
run_hpa_enforce_hugify(void) {
	return test_no_reentrancy(test_experimental_hpa_enforce_hugify);
}

static test_status_t
run_hpa_vec_small(void) {
	return test_no_reentrancy(test_vectorized_failure_fallback,
	    test_more_regions_purged_from_one_page);
}

static test_status_t
run_hpa_vec_large(void) {
	return test_no_reentrancy(
	    test_vectorized_purge, test_purge_more_than_one_batch_pages);
}

static const test_config_t hpa_configs[] = {
	{
		"default",
		"process_madvise_max_batch:0,"
		"experimental_hpa_start_huge_if_thp_always:false",
		hpa_supported,
		run_hpa_default,
	},
	{
		"thp_always",
		"process_madvise_max_batch:0,"
		"experimental_hpa_start_huge_if_thp_always:true",
		hpa_supported,
		run_hpa_thp_always,
	},
	{
		"enforce_hugify",
		"process_madvise_max_batch:0,"
		"experimental_hpa_start_huge_if_thp_always:false,"
		"experimental_hpa_enforce_hugify:true",
		hpa_supported,
		run_hpa_enforce_hugify,
	},
	{
		"vec_small",
		"process_madvise_max_batch:2,"
		"experimental_hpa_start_huge_if_thp_always:false",
		hpa_vec_purge_supported,
		run_hpa_vec_small,
	},
	{
		"vec_large",
		"process_madvise_max_batch:64",
		hpa_vec_purge_large_supported,
		run_hpa_vec_large,
	},
};

int
main(void) {
	/*
	 * These trigger unused-function warnings on CI runs, even if declared
	 * with static inline.
	 */
	(void)mem_tree_empty;
	(void)mem_tree_last;
	(void)mem_tree_search;
	(void)mem_tree_nsearch;
	(void)mem_tree_psearch;
	(void)mem_tree_iter;
	(void)mem_tree_reverse_iter;
	(void)mem_tree_destroy;
	return test_configs(
	    hpa_configs, sizeof(hpa_configs) / sizeof(hpa_configs[0]));
}
