#include "test/jemalloc_test.h"

static uint32_t nuser_hook_calls;
static bool     is_registered = false;
static void
test_cb(bool is_alloc, uint64_t tallocated, uint64_t tdallocated) {
	++nuser_hook_calls;
}

static user_hook_object_t tobj = {
    .callback = &test_cb, .interval = 10, .is_alloc_only = false};

TEST_BEGIN(test_next_event_fast) {
	tsd_t   *tsd = tsd_fetch();
	te_ctx_t ctx;
	te_ctx_get(tsd, &ctx, true);

	if (!is_registered) {
		is_registered = 0
		    == te_register_user_handler(tsd_tsdn(tsd), &tobj);
	}
	assert_true(is_registered || !config_stats, "Register user handler");
	nuser_hook_calls = 0;

	te_ctx_last_event_set(&ctx, 0);
	te_ctx_current_bytes_set(&ctx, TE_NEXT_EVENT_FAST_MAX - 8U);
	te_ctx_next_event_set(tsd, &ctx, TE_NEXT_EVENT_FAST_MAX);

	uint64_t *waits = tsd_te_datap_get_unsafe(tsd)->alloc_wait;
	for (size_t i = 0; i < te_alloc_count; i++) {
		if (waits[i] > 0U) {
			waits[i] = TE_NEXT_EVENT_FAST_MAX;
		}
	}

	/* Test next_event_fast rolling back to 0. */
	void *p = malloc(16U);
	assert_true(
	    nuser_hook_calls == 1 || !config_stats, "Expected alloc call");
	assert_ptr_not_null(p, "malloc() failed");
	free(p);

	/* Test next_event_fast resuming to be equal to next_event. */
	void *q = malloc(SC_SMALL_MAXCLASS);
	assert_ptr_not_null(q, "malloc() failed");
	free(q);
}
TEST_END

/*
 * Place thread_deallocated just below the cap on the fast threshold, with a
 * dalloc event due there.
 */
static void
dalloc_event_due_at_cap(tsd_t *tsd, te_ctx_t *ctx) {
	te_ctx_get(tsd, ctx, false);
	te_ctx_last_event_set(ctx, 0);
	te_ctx_current_bytes_set(ctx, TE_NEXT_EVENT_FAST_MAX - 1U);
	te_ctx_next_event_set(tsd, ctx, TE_NEXT_EVENT_FAST_MAX);
	uint64_t *waits = tsd_te_datap_get_unsafe(tsd)->dalloc_wait;
	for (size_t i = 0; i < te_dalloc_count; i++) {
		if (waits[i] > 0U) {
			waits[i] = TE_NEXT_EVENT_FAST_MAX;
		}
	}
}

TEST_BEGIN(test_next_event_fast_unsized_free) {
	tsd_t *tsd = tsd_fetch();
	/* Sampled objects and slow TSD never reach the free fast path. */
	test_skip_if(opt_prof || !tsd_fast(tsd));
	/* Have the tcache cache the largest small class at any page size. */
	size_t tcache_max = SC_SMALL_MAXCLASS;
	expect_d_eq(mallctl("thread.tcache.max", NULL, NULL, &tcache_max,
	                sizeof(tcache_max)),
	    0, "Unexpected mallctl() failure");

	te_ctx_t ctx;
	void    *p = malloc(SC_SMALL_MAXCLASS);
	assert_ptr_not_null(p, "malloc() failed");
	dalloc_event_due_at_cap(tsd, &ctx);
	free(p);
	expect_u64_eq(te_ctx_last_event_get(&ctx),
	    te_ctx_current_bytes_get(&ctx), "free() skipped a due event");

	p = malloc(SC_SMALL_MAXCLASS);
	assert_ptr_not_null(p, "malloc() failed");
	dalloc_event_due_at_cap(tsd, &ctx);
	void *q = realloc(p, 1);
	assert_ptr_not_null(q, "realloc() failed");
	expect_u64_eq(te_ctx_last_event_get(&ctx),
	    te_ctx_current_bytes_get(&ctx), "realloc() skipped a due event");
	free(q);
}
TEST_END

static void
wait_set_test_cb(bool is_alloc, uint64_t tallocated, uint64_t tdallocated) {
	(void)is_alloc;
	(void)tallocated;
	(void)tdallocated;
}

static user_hook_object_t mid_interval_uobj = {
    .callback = &wait_set_test_cb,
    .interval = 64000,
    .is_alloc_only = false,
};

static user_hook_object_t short_interval_uobj = {
    .callback = &wait_set_test_cb,
    .interval = 4096,
    .is_alloc_only = false,
};

TEST_BEGIN(test_te_event_wait_set) {
	test_skip_if(opt_tcache_gc_incr_bytes < 8192);
	tsd_t   *tsd = tsd_fetch();
	te_ctx_t ctx;
	te_ctx_get(tsd, &ctx, false);

	/* Reset dalloc events to a clean state and advance current past last. */
	tsd_te_init(tsd);
	uint64_t base = te_ctx_current_bytes_get(&ctx);
	uint64_t step = 2048;
	thread_dalloc_event(tsd, (size_t)step);
	assert_u64_eq(te_ctx_last_event_get(&ctx), base,
	    "Small advance should not trigger");

	/* Shorten wait relative to current without moving last_event. */
	te_event_wait_set(tsd, false, te_dalloc_tcache_gc, 1024);
	expect_u64_eq(te_ctx_last_event_get(&ctx), base,
	    "te_event_wait_set must not shift last_event");
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->dalloc_wait[te_dalloc_tcache_gc],
	    step + 1024, "Wait should be stored relative to last_event");
	expect_u64_eq(te_ctx_next_event_get(&ctx), base + step + 1024,
	    "next_event should match shortened wait");

	/* Saturate at TE_MAX_START_WAIT without wrapping when elapsed > 0. */
	te_event_wait_set(tsd, false, te_dalloc_tcache_gc, TE_MAX_START_WAIT);
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->dalloc_wait[te_dalloc_tcache_gc],
	    TE_MAX_START_WAIT, "Wait must saturate instead of wrapping");

	/*
	 * Bug 1 regression: registering a user hook with
	 * cur_wait < interval < orig_wait must store the wait relative to
	 * last_event so te_assert_invariants() holds.
	 */
	tsd_te_init(tsd);
	thread_dalloc_event(tsd, (size_t)step);
	expect_d_eq(
	    te_register_user_handler(tsd_tsdn(tsd), &mid_interval_uobj), 0,
	    "Registering mid-interval user hook should succeed");
	te_assert_invariants(tsd);

	/*
	 * Bug 2 regression: registering a user hook with interval < cur_wait
	 * must not shift last_event and extend other active events' waits.
	 */
	tsd_te_init(tsd);
	uint64_t gc_orig_wait = tsd_te_datap_get_unsafe(tsd)
	                            ->dalloc_wait[te_dalloc_tcache_gc];
	thread_dalloc_event(tsd, (size_t)step);
	expect_d_eq(
	    te_register_user_handler(tsd_tsdn(tsd), &short_interval_uobj), 0,
	    "Registering short-interval user hook should succeed");
	uint64_t gc_rem_wait = tsd_te_datap_get_unsafe(tsd)
	                           ->dalloc_wait[te_dalloc_tcache_gc]
	    - (te_ctx_current_bytes_get(&ctx) - te_ctx_last_event_get(&ctx));
	expect_u64_eq(gc_rem_wait, gc_orig_wait - step,
	    "Short user hook must not extend other events' remaining wait");
	te_assert_invariants(tsd);

	tsd_te_init(tsd);
}
TEST_END

static uint64_t mock_handler_ret_wait;
static unsigned mock_handler_calls;
static bool     mock_handler_last_is_alloc;

static uint64_t
mock_gc_event_handler(tsd_t *tsd, bool is_alloc) {
	(void)tsd;
	mock_handler_calls++;
	mock_handler_last_is_alloc = is_alloc;
	return mock_handler_ret_wait;
}

TEST_BEGIN(test_event_handler_return_wait) {
	uint64_t min_wait = opt_tcache_gc_incr_bytes;
	test_skip_if(min_wait < 4096 || min_wait > TE_MAX_INTERVAL / 4);
	tsd_t *tsd = tsd_fetch();
	uint64_t (*orig_handler)(tsd_t *, bool) =
	    tcache_gc_te_handler.event_handler;
	tcache_gc_te_handler.event_handler = &mock_gc_event_handler;

	/* Returning 0 keeps the scheduled default wait (dalloc side). */
	tsd_te_init(tsd);
	mock_handler_calls = 0;
	mock_handler_last_is_alloc = true;
	mock_handler_ret_wait = 0;
	thread_dalloc_event(tsd, (size_t)min_wait);
	expect_u_eq(mock_handler_calls, 1, "Handler should run on dalloc");
	expect_false(mock_handler_last_is_alloc, "Expected is_alloc == false");
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->dalloc_wait[te_dalloc_tcache_gc],
	    min_wait, "Returning 0 should keep default wait");

	/* Returning a shorter wait reschedules both waits[ev] and next_event. */
	te_ctx_t dctx;
	te_ctx_get(tsd, &dctx, false);
	mock_handler_ret_wait = min_wait / 2;
	thread_dalloc_event(tsd, (size_t)min_wait);
	expect_u_eq(mock_handler_calls, 2, "Handler should run again");
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->dalloc_wait[te_dalloc_tcache_gc],
	    min_wait / 2, "Returned wait should update dalloc_wait");
	expect_u64_eq(te_ctx_next_event_get(&dctx),
	    te_ctx_current_bytes_get(&dctx) + min_wait / 2,
	    "Returned shorter wait should pull next_event in");

	/* Returning a longer wait on alloc passes is_alloc == true and updates wait. */
	tsd_te_init(tsd);
	mock_handler_calls = 0;
	mock_handler_last_is_alloc = false;
	mock_handler_ret_wait = min_wait * 4;
	thread_alloc_event(tsd, (size_t)min_wait);
	expect_u_eq(mock_handler_calls, 1, "Handler should run on alloc");
	expect_true(mock_handler_last_is_alloc, "Expected is_alloc == true");
	expect_u64_eq(
	    tsd_te_datap_get_unsafe(tsd)->alloc_wait[te_alloc_tcache_gc],
	    min_wait * 4, "Returned wait should update alloc_wait");

	tcache_gc_te_handler.event_handler = orig_handler;
	tsd_te_init(tsd);
}
TEST_END

int
main(void) {
	return test(test_event_handler_return_wait, test_te_event_wait_set,
	    test_next_event_fast, test_next_event_fast_unsized_free);
}
