#include "test/jemalloc_test.h"
#include "test/sleep.h"

#include "jemalloc/internal/hpa_shard_set.h"

TEST_BEGIN(test_hpa_background_thread_a0_initialized) {
	/*
	 * Arena 0 has dedicated initialization path.  We'd like to make sure
	 * deferral_allowed value initialized correctly from the start of the
	 * application.
	 */
	test_skip_if(!config_stats);
	test_skip_if(!hpa_supported());
	test_skip_if(!have_background_thread);
	test_skip_if(san_guard_enabled());

	bool   enabled = false;
	size_t sz = sizeof(enabled);
	int err = mallctl("background_thread", (void *)&enabled, &sz, NULL, 0);
	expect_d_eq(err, 0, "Unexpected mallctl() failure");
	expect_true(enabled, "Background thread should be enabled");

	arena_t *a0 = arena_get(TSDN_NULL, 0, false);
	expect_ptr_ne(a0, NULL, "");
	/*
	 * With the HPA shard sets, arena 0 allocates from their shards instead
	 * of its own HPA shard.
	 */
	hpa_shard_sets_t *sets = &hpa_shard_sets_global;
	bool              on_sets = pa_shard_on_hpa_sets(&a0->pa_shard);
	expect_b_eq(on_sets, opt_hpa_shard_sets,
	    "Arena 0 should be on the HPA shard sets if they are on");
	expect_true(atomic_load_b(&a0->pa_shard.use_hpa, ATOMIC_RELAXED),
	    "Arena 0 should use the HPA");
	expect_b_eq(a0->pa_shard.ever_used_hpa, !on_sets,
	    "Arena 0 should have an HPA shard of its own unless on the sets");
	if (!on_sets) {
		bool deferral_allowed = a0->pa_shard.hpa.opts.deferral_allowed;
		expect_true(deferral_allowed,
		    "Should have deferral_allowed option enabled for arena #0");
	}
	for (unsigned i = 0; i < sets->nsets; i++) {
		expect_true(sets->sets[i].opts.deferral_allowed,
		    "Should have deferral_allowed option enabled for set #%u",
		    i);
	}
}
TEST_END

static void
sleep_for_background_thread_interval(void) {
	/*
	 * The sleep interval set in our .sh file is 50ms.  So it likely will
	 * run if we sleep for four times that.
	 */
	sleep_ns(200 * 1000 * 1000);
}

static unsigned
create_arena(void) {
	unsigned arena_ind;
	size_t   sz;

	sz = sizeof(unsigned);
	expect_d_eq(mallctl("arenas.create", (void *)&arena_ind, &sz, NULL, 2),
	    0, "Unexpected mallctl() failure");
	return arena_ind;
}

static size_t
get_empty_ndirty(unsigned arena_ind) {
	int      err;
	size_t   ndirty_huge;
	size_t   ndirty_nonhuge;
	uint64_t epoch = 1;
	size_t   sz = sizeof(epoch);
	err = je_mallctl(
	    "epoch", (void *)&epoch, &sz, (void *)&epoch, sizeof(epoch));
	expect_d_eq(0, err, "Unexpected mallctl() failure");

	size_t mib[6];
	size_t miblen = sizeof(mib) / sizeof(mib[0]);
	err = mallctlnametomib(
	    "stats.arenas.0.hpa_shard.empty_slabs.ndirty_nonhuge", mib,
	    &miblen);
	expect_d_eq(0, err, "Unexpected mallctlnametomib() failure");

	sz = sizeof(ndirty_nonhuge);
	mib[2] = arena_ind;
	err = mallctlbymib(mib, miblen, &ndirty_nonhuge, &sz, NULL, 0);
	expect_d_eq(0, err, "Unexpected mallctlbymib() failure");

	err = mallctlnametomib(
	    "stats.arenas.0.hpa_shard.empty_slabs.ndirty_huge", mib, &miblen);
	expect_d_eq(0, err, "Unexpected mallctlnametomib() failure");

	sz = sizeof(ndirty_huge);
	mib[2] = arena_ind;
	err = mallctlbymib(mib, miblen, &ndirty_huge, &sz, NULL, 0);
	expect_d_eq(0, err, "Unexpected mallctlbymib() failure");

	return ndirty_huge + ndirty_nonhuge;
}

static void
set_background_thread_enabled(bool enabled) {
	int err;
	err = je_mallctl(
	    "background_thread", NULL, NULL, &enabled, sizeof(enabled));
	expect_d_eq(0, err, "Unexpected mallctl failure");
}

static void
wait_until_thread_is_enabled(unsigned arena_id) {
	tsd_t *tsd = tsd_fetch();

	bool sleeping = false;
	int  iterations = 0;
	do {
		background_thread_info_t *info = background_thread_info_get(
		    arena_id);
		malloc_mutex_lock(tsd_tsdn(tsd), &info->mtx);
		malloc_mutex_unlock(tsd_tsdn(tsd), &info->mtx);
		sleeping = background_thread_indefinite_sleep(info);
		assert_d_lt(iterations, UINT64_C(1000000),
		    "Waiting for a thread to start for too long");
	} while (!sleeping);
}

static void
expect_purging(unsigned arena_ind) {
	size_t empty_ndirty = get_empty_ndirty(arena_ind);
	expect_zu_eq(0, empty_ndirty, "Expected arena to start unused.");

	void *ptrs[2];
	ptrs[0] = mallocx(PAGE, MALLOCX_TCACHE_NONE | MALLOCX_ARENA(arena_ind));
	ptrs[1] = mallocx(PAGE, MALLOCX_TCACHE_NONE | MALLOCX_ARENA(arena_ind));

	empty_ndirty = get_empty_ndirty(arena_ind);
	expect_zu_eq(0, empty_ndirty, "All pages should be active");

	dallocx(ptrs[0], MALLOCX_TCACHE_NONE);
	expect_true(empty_ndirty == 0 || empty_ndirty == 1,
	    "Unexpected extra dirty page count: %zu", empty_ndirty);

	/*
	 * Wait for at least hpa_min_purge_interval_ms to trigger purge on next
	 * deallocation.
	 */
	sleep_for_background_thread_interval();

	dallocx(ptrs[1], MALLOCX_TCACHE_NONE);
	empty_ndirty = get_empty_ndirty(arena_ind);
	expect_zu_eq(0, empty_ndirty, "There are should be no dirty pages");
}

static void
expect_deferred_purging(unsigned arena_ind) {
	size_t empty_ndirty;

	empty_ndirty = get_empty_ndirty(arena_ind);
	expect_zu_eq(0, empty_ndirty, "Expected arena to start unused.");

	/*
	 * It's possible that we get unlucky with our stats collection timing,
	 * and the background thread runs in between the deallocation and the
	 * stats collection.  So we retry 10 times, and see if we *ever* see
	 * deferred reclamation.
	 */
	bool observed_dirty_page = false;
	for (int i = 0; i < 10; i++) {
		void *ptr = mallocx(
		    PAGE, MALLOCX_TCACHE_NONE | MALLOCX_ARENA(arena_ind));
		empty_ndirty = get_empty_ndirty(arena_ind);
		expect_zu_eq(0, empty_ndirty, "All pages should be active");
		dallocx(ptr, MALLOCX_TCACHE_NONE);
		empty_ndirty = get_empty_ndirty(arena_ind);
		expect_true(empty_ndirty == 0 || empty_ndirty == 1 || opt_prof,
		    "Unexpected extra dirty page count: %zu", empty_ndirty);
		if (empty_ndirty > 0) {
			observed_dirty_page = true;
			break;
		}
	}
	expect_true(observed_dirty_page, "");

	/*
	 * Now wait for the background thread to purge the deferred dirty page.
	 * An idle background thread sleeps indefinitely until signaled, so a
	 * missed wakeup on the deallocation path could stall us under heavy test
	 * load.  Wake it up explicitly on every iteration so purging proceeds at our
	 * polling rate.  A thread that never purges fails the assertion below
	 * after we give up on 100 retries.
	 */
	tsd_t *tsd = tsd_fetch();
	background_thread_info_t *info = background_thread_info_get(arena_ind);
	unsigned retry = 0;
	while ((empty_ndirty = get_empty_ndirty(arena_ind)) > 0
	    && (retry++ < 100)) {
		malloc_mutex_lock(tsd_tsdn(tsd), &info->mtx);
		background_thread_wakeup_early(info, NULL);
		malloc_mutex_unlock(tsd_tsdn(tsd), &info->mtx);
		sleep_for_background_thread_interval();
	}

	expect_zu_eq(0, empty_ndirty, "Should have seen a background purge");
}

TEST_BEGIN(test_hpa_background_thread_purges) {
	test_skip_if(!config_stats);
	test_skip_if(!hpa_supported());
	test_skip_if(!have_background_thread);
	/* Skip since guarded pages cannot be allocated from hpa. */
	test_skip_if(san_guard_enabled());

	unsigned arena_ind = create_arena();
	/*
	 * Our .sh sets dirty mult to 0, so all dirty pages should get purged
	 * any time any thread frees.
	 */
	expect_deferred_purging(arena_ind);
}
TEST_END

TEST_BEGIN(test_hpa_background_thread_enable_disable) {
	test_skip_if(!config_stats);
	test_skip_if(!hpa_supported());
	test_skip_if(!have_background_thread);
	/* Skip since guarded pages cannot be allocated from hpa. */
	test_skip_if(san_guard_enabled());

	unsigned arena_ind = create_arena();

	set_background_thread_enabled(false);
	expect_purging(arena_ind);

	set_background_thread_enabled(true);
	wait_until_thread_is_enabled(arena_ind);
	expect_deferred_purging(arena_ind);
}
TEST_END

/* Times arena_ind's background thread went to sleep. */
static uint64_t
get_n_runs(unsigned arena_ind) {
	background_thread_info_t *info = background_thread_info_get(arena_ind);
	malloc_mutex_lock(tsdn_fetch(), &info->mtx);
	uint64_t n_runs = info->tot_n_runs;
	malloc_mutex_unlock(tsdn_fetch(), &info->mtx);
	return n_runs;
}

/*
 * Waits up to 2s for arena_ind's background thread to sleep with no deadline,
 * and returns get_n_runs(arena_ind).  A thread just woken still looks idle
 * until it runs, so nothing should wake it right before the call.
 */
static uint64_t
wait_until_idle(unsigned arena_ind) {
	background_thread_info_t *info = background_thread_info_get(arena_ind);
	for (unsigned i = 0;
	    i < 200 && !background_thread_indefinite_sleep(info); i++) {
		sleep_ns(10 * 1000 * 1000);
	}
	assert_true(background_thread_indefinite_sleep(info),
	    "Thread did not become idle");
	return get_n_runs(arena_ind);
}

/*
 * Waits up to 2s for arena_ind's background thread to go back to sleep after
 * n_runs.
 */
static bool
wait_until_ran(unsigned arena_ind, uint64_t n_runs) {
	for (unsigned i = 0; i < 200 && get_n_runs(arena_ind) == n_runs; i++) {
		sleep_ns(10 * 1000 * 1000);
	}
	return get_n_runs(arena_ind) != n_runs;
}

TEST_BEGIN(test_hpa_large_alloc_wakes) {
	test_skip_if(!config_stats || !hpa_supported() || !have_background_thread
	    || san_guard_enabled());
	/*
	 * One large extent makes its pageslab a hugification candidate.  With
	 * no hugify delay, the thread is idle again soon after the free.
	 */
	size_t           usize = SC_LARGE_MINCLASS;
	size_t           esize = usize + sz_large_pad;
	hpa_shard_opts_t saved_opts = opt_hpa_opts;
	opt_hpa_opts.slab_max_alloc = esize;
	opt_hpa_opts.hugification_threshold = esize;
	opt_hpa_opts.hugify_style = hpa_hugify_style_lazy;
	opt_hpa_opts.hugify_delay_ms = 0;
	unsigned arena_ind = create_arena();
	opt_hpa_opts = saved_opts;

	uint64_t n_runs = wait_until_idle(arena_ind);
	int      flags = MALLOCX_ARENA(arena_ind) | MALLOCX_TCACHE_NONE;
	void    *p = mallocx(usize, flags);
	assert_ptr_not_null(p, "Allocation failed");
	expect_true(wait_until_ran(arena_ind, n_runs),
	    "Large allocations did not wake the arena's background thread");
	dallocx(p, flags);
}
TEST_END

TEST_BEGIN(test_pac_large_alloc_wakes) {
	test_skip_if(!config_stats || !hpa_supported()
	    || !have_background_thread || san_guard_enabled()
	    || !sz_large_size_classes_disabled());
	/*
	 * The PAC serves this size, above slab_max_alloc.  It falls between large
	 * size classes, so without them the PAC allocates up to the next class
	 * and frees the trail as dirty pages.  With no decay delay, none linger
	 * past the test.
	 */
	size_t   usize = 8 * SC_LARGE_MINCLASS + PAGE;
	unsigned arena_ind = create_arena();
	ssize_t  decay_ms = 0;
	char     cmd[64];
	snprintf(cmd, sizeof(cmd), "arena.%u.dirty_decay_ms", arena_ind);
	assert_d_eq(mallctl(cmd, NULL, NULL, &decay_ms, sizeof(decay_ms)), 0,
	    "Unexpected mallctl() failure");

	uint64_t n_runs = wait_until_idle(arena_ind);
	int      flags = MALLOCX_ARENA(arena_ind) | MALLOCX_TCACHE_NONE;
	void    *p = mallocx(usize, flags);
	assert_ptr_not_null(p, "Allocation failed");
	edata_t *edata = emap_edata_lookup(tsdn_fetch(), &arena_emap_global, p);
	assert_u_eq(edata_pai_get(edata), EXTENT_PAI_PAC, "Expected PAC");
	expect_true(wait_until_ran(arena_ind, n_runs),
	    "Large allocations did not wake the arena's background thread");
	dallocx(p, flags);
}
TEST_END

TEST_BEGIN(test_hpa_purge_wakes) {
	test_skip_if(!config_stats || !hpa_supported() || !have_background_thread
	    || san_guard_enabled());
	/* An SEC keeps the freed extent until the purge flushes it. */
	size_t           usize = SC_LARGE_MINCLASS;
	size_t           esize = usize + sz_large_pad;
	hpa_shard_opts_t saved_opts = opt_hpa_opts;
	sec_opts_t       saved_sec_opts = opt_hpa_sec_opts;
	opt_hpa_opts.slab_max_alloc = esize;
	opt_hpa_sec_opts.nshards = 1;
	opt_hpa_sec_opts.max_alloc = esize;
	opt_hpa_sec_opts.max_bytes = HUGEPAGE;
	unsigned arena_ind = create_arena();
	opt_hpa_opts = saved_opts;
	opt_hpa_sec_opts = saved_sec_opts;

	int   flags = MALLOCX_ARENA(arena_ind) | MALLOCX_TCACHE_NONE;
	void *p = mallocx(usize, flags);
	assert_ptr_not_null(p, "Allocation failed");
	dallocx(p, flags);
	uint64_t n_runs = wait_until_idle(arena_ind);
	char     cmd[64];
	snprintf(cmd, sizeof(cmd), "arena.%u.purge", arena_ind);
	assert_d_eq(mallctl(cmd, NULL, NULL, NULL, 0), 0, "Purge failed");
	expect_true(wait_until_ran(arena_ind, n_runs),
	    "The purge did not wake the arena's background thread");
}
TEST_END

TEST_BEGIN(test_hpa_sets_wake_follows_component) {
	test_skip_if(!config_stats || !opt_hpa_shard_sets || !hpa_supported()
	    || !have_background_thread || san_guard_enabled()
	    || SC_LARGE_MINCLASS + sz_large_pad > opt_hpa_opts.slab_max_alloc);

	/* On arena 1, the sets serve SC_LARGE_MINCLASS. */
	int   flags = MALLOCX_ARENA(1) | MALLOCX_TCACHE_NONE;
	void *p = mallocx(SC_LARGE_MINCLASS, flags);
	assert_ptr_not_null(p, "Allocation failed");
	edata_t *edata = emap_edata_lookup(tsdn_fetch(), &arena_emap_global, p);
	assert_u_eq(edata_pai_get(edata), EXTENT_PAI_HPA, "Expected HPA");

	/* Thread 0 drives the sets; arena 1's work goes to thread 1. */
	assert_ptr_ne(background_thread_info_get(0),
	    background_thread_info_get(1),
	    "Arena 1 must have a different background thread");

	/* HPA work wakes only thread 0. */
	uint64_t sets_runs = wait_until_idle(0);
	uint64_t arena_runs = wait_until_idle(1);
	dallocx(p, flags);
	expect_true(
	    wait_until_ran(0, sets_runs), "HPA work did not wake thread 0");
	/* Give a thread woken by mistake time to run. */
	sleep_for_background_thread_interval();
	expect_u64_eq(get_n_runs(1), arena_runs, "HPA work woke thread 1");

	/*
	 * PAC work, here a free, wakes only arena 1's thread.  The PAC serves
	 * sizes above slab_max_alloc.  The extent size is a size class, so the
	 * allocation leaves no trail, whose wake could run after the baselines
	 * and pass the check.  With no decay delay, the freed pages don't keep
	 * thread 1 busy.
	 */
	ssize_t decay_ms = 0;
	ssize_t old_decay_ms;
	size_t  sz = sizeof(old_decay_ms);
	assert_d_eq(mallctl("arena.1.dirty_decay_ms", &old_decay_ms, &sz,
	                &decay_ms, sizeof(decay_ms)),
	    0, "Unexpected mallctl() failure");
	p = mallocx(2 * opt_hpa_opts.slab_max_alloc - sz_large_pad, flags);
	assert_ptr_not_null(p, "Allocation failed");
	edata = emap_edata_lookup(tsdn_fetch(), &arena_emap_global, p);
	assert_u_eq(edata_pai_get(edata), EXTENT_PAI_PAC, "Expected PAC");
	sets_runs = wait_until_idle(0);
	arena_runs = wait_until_idle(1);
	dallocx(p, flags);
	expect_true(
	    wait_until_ran(1, arena_runs), "PAC work did not wake thread 1");
	sleep_for_background_thread_interval();
	expect_u64_eq(get_n_runs(0), sets_runs, "PAC work woke thread 0");
	assert_d_eq(mallctl("arena.1.dirty_decay_ms", NULL, NULL, &old_decay_ms,
	                sizeof(old_decay_ms)),
	    0, "Unexpected mallctl() failure");
}
TEST_END

int
main(void) {
	/*
	 * OK, this is a sort of nasty hack.  We don't want to add *another*
	 * config option for HPA (the intent is that it becomes available on
	 * more platforms over time, and we're trying to prune back config
	 * options generally.  But we'll get initialization errors on other
	 * platforms if we set hpa:true in the MALLOC_CONF (even if we set
	 * abort_conf:false as well).  So we reach into the internals and set
	 * them directly, but only if we know that we're actually going to do
	 * something nontrivial in the tests.
	 */
	if (config_stats && hpa_supported() && have_background_thread) {
		opt_hpa = true;
		opt_background_thread = true;
	}
	return test_no_reentrancy(
	    /*
	     * Unfortunately, order of tests is important here.  We need to
	     * make sure arena #0 initialized correctly, before we start
	     * turning background thread on and off in other tests.
	     */
	    test_hpa_background_thread_a0_initialized,
	    test_hpa_background_thread_purges,
	    test_hpa_background_thread_enable_disable,
	    test_hpa_large_alloc_wakes,
	    test_pac_large_alloc_wakes,
	    test_hpa_purge_wakes,
	    test_hpa_sets_wake_follows_component);
}
