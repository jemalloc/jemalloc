#include "test/jemalloc_test.h"

/*
 * The .sh turns on the shard sets with an invalid layout, without aborting:
 * initialization falls back to an HPA shard per arena, which the layout
 * mallctls show although opt.hpa_shard_sets stays on.
 */
TEST_BEGIN(test_invalid_layout_fallback) {
	test_skip_if(!hpa_supported());

	bool   enabled = false;
	size_t sz = sizeof(enabled);
	expect_d_eq(mallctl("opt.hpa_shard_sets", &enabled, &sz, NULL, 0), 0,
	    "Unexpected mallctl() failure");
	expect_true(enabled, "the option should stay on");
	unsigned n;
	sz = sizeof(n);
	expect_d_eq(mallctl("hpa.nshard_sets", &n, &sz, NULL, 0), 0,
	    "Unexpected mallctl() failure");
	expect_u_eq(n, 0, "no sets should be booted");
	expect_d_eq(mallctl("hpa.shard_sets.0.nshards", &n, &sz, NULL, 0),
	    ENOENT, "set 0 should not exist");
	arena_t *a0 = arena_get(tsd_tsdn(tsd_fetch()), 0, false);
	expect_ptr_not_null(
	    a0->pa_shard.hpa, "arena 0 should have an HPA shard of its own");
}
TEST_END

int
main(void) {
	/*
	 * hpa:true in the .sh would fail jemalloc's initialization where the
	 * HPA is not supported, so turn the HPA on here with guards.
	 */
	if (hpa_supported()) {
		opt_hpa = true;
	}
	return test_no_reentrancy(test_invalid_layout_fallback);
}
