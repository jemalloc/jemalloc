#include "test/jemalloc_test.h"

#include "jemalloc/internal/deferral.h"
#include "jemalloc/internal/hpa_shard_set.h"

/*
 * Except where noted, these tests exercise the routing logic in isolation: no
 * shards are constructed, so no hugepages are mapped.  They check the two
 * decisions the design makes: 1. size to shard set, from the fixed bands and
 * the shard count of each, and 2. shard set to shard.
 */

/* Real objects used only to give the test slots distinct shard pointers. */
#define TEST_MAX_SHARDS 16
static hpa_shard_t test_shards[TEST_MAX_SHARDS];
/* Slot storage for hand-built sets, carved up in shard_sets_init(). */
static atomic_p_t test_slots[TEST_MAX_SHARDS];

static void
shard_sets_init(hpa_shard_sets_t *sets, unsigned nsets, const size_t *bounds,
    const unsigned *nshards) {
	memset(sets, 0, sizeof(*sets));
	sets->nsets = nsets;
	unsigned next_shard = 0;
	for (unsigned i = 0; i < nsets; i++) {
		assert_u_le(next_shard + nshards[i], TEST_MAX_SHARDS,
		    "test configuration too large");
		sets->sets[i].size_max = bounds[i];
		sets->sets[i].nshards = nshards[i];
		sets->sets[i].shards = &test_slots[next_shard];
		for (unsigned j = 0; j < nshards[i]; j++) {
			atomic_store_p(&sets->sets[i].shards[j],
			    &test_shards[next_shard + j], ATOMIC_RELAXED);
		}
		next_shard += nshards[i];
	}
	sets->initialized = true;
}

static unsigned
route_to_test_shard(
    hpa_shard_sets_t *sets, size_t size, unsigned affinity) {
	hpa_shard_t *shard = hpa_route(
	    TSDN_NULL, sets, sz_s2u(size), affinity);
	assert_ptr_not_null(shard, "size %zu routed to no shard", size);
	return (unsigned)(shard - test_shards);
}

/* Real shard sets with their own base, for tests that create shards. */
typedef struct real_sets_s {
	base_t          *base;
	edata_cache_t    edata_cache;
	emap_t           emap;
	hpa_central_t    central;
	hpa_shard_sets_t sets;
} real_sets_t;

/* Allocates and boots two sets of four slots each; all slots start empty. */
static real_sets_t *
real_sets_create(tsdn_t *tsdn) {
	/* emap's radix-tree root is too large for the default Windows stack. */
	real_sets_t *rs = calloc(1, sizeof(*rs));
	assert_ptr_not_null(rs, "");

	rs->base = base_new(tsdn, /* ind */ 0, &ehooks_default_extent_hooks,
	    /* metadata_use_hooks */ true);
	assert_ptr_not_null(rs->base, "");
	assert_false(edata_cache_init(&rs->edata_cache, rs->base), "");
	assert_false(emap_init(&rs->emap, rs->base, /* zeroed */ false), "");
	assert_false(
	    hpa_central_init(&rs->central, rs->base, &hpa_hooks_default), "");

	/* Set 0 is the first band, set 1 every larger size the HPA serves. */
	hpa_shard_sets_config_t config;
	memset(&config, 0, sizeof(config));
	config.mode = hpa_shard_sets_mode_fixed;
	config.nshards[0] = 4;
	config.nshards[1] = 4;

	memset(&rs->sets, 0, sizeof(rs->sets));
	assert_false(hpa_shard_sets_boot(tsdn, &rs->sets, rs->base,
	    &rs->central, &rs->emap, &rs->edata_cache, &config, &opt_hpa_opts,
	    &opt_hpa_sec_opts), "booting the shard sets failed");
	return rs;
}

static void
real_sets_destroy(tsdn_t *tsdn, real_sets_t *rs) {
	base_delete(tsdn, rs->base);
	rtree_ctx_data_init(tsd_rtree_ctx(tsd_fetch()));
	free(rs);
}

/*
 * Whether hpa_alloc() takes the extent behind an allocation of usize: a slab
 * for every small size, and a large extent, usize plus sz_large_pad, up to
 * slab_max_alloc.
 */
static bool
hpa_serves(size_t usize, size_t slab_max_alloc) {
	return usize <= SC_SMALL_MAXCLASS
	    || usize + sz_large_pad <= slab_max_alloc;
}

/*
 * Checks a booted layout against the band rule, worked out independently for
 * every usable size up to HUGEPAGE: usize falls in the first band whose bound
 * covers it and routes to the set started by the nearest band at or below that
 * one with shards, or to no set if the HPA does not serve it.
 */
static void
expect_layout(hpa_shard_sets_t *sets, const hpa_shard_sets_config_t *config,
    size_t slab_max_alloc) {
	unsigned nsets = 0;
	for (size_t usize = sz_s2u(1); usize <= HUGEPAGE;
	    usize = sz_s2u(usize + 1)) {
		hpa_shard_set_t *shard_set = hpa_shard_sets_lookup(sets, usize);
		if (!hpa_serves(usize, slab_max_alloc)) {
			expect_ptr_null(shard_set,
			    "the HPA does not serve size %zu", usize);
			continue;
		}
		unsigned band = 0;
		while (usize > hpa_shard_set_band_max[band]) {
			band++;
		}
		unsigned set = 0;
		unsigned start = 0;
		for (unsigned b = 1; b <= band; b++) {
			if (config->nshards[b] != 0) {
				set++;
				start = b;
			}
		}
		expect_ptr_eq(shard_set, &sets->sets[set],
		    "size %zu in band %u should route to set %u", usize, band,
		    set);
		expect_u_eq(sets->sets[set].nshards, config->nshards[start],
		    "set %u should have the shards of band %u", set, start);
		nsets = set + 1;
	}
	expect_u_eq(sets->nsets, nsets, "unexpected number of sets");
	expect_ptr_null(hpa_shard_sets_lookup(sets, sz_s2u(HUGEPAGE + 1)),
	    "a size above the last band should have no set");
}

TEST_BEGIN(test_boot_layout) {
	test_skip_if(!hpa_supported());

	/* The bands are fixed: 4K to 512K by powers of two, then HUGEPAGE. */
	for (unsigned i = 0; i < HPA_SHARD_SET_NBANDS - 1; i++) {
		expect_zu_eq(hpa_shard_set_band_max[i], (size_t)4096 << i,
		    "band %u", i);
	}
	expect_zu_eq(hpa_shard_set_band_max[HPA_SHARD_SET_NBANDS - 1], HUGEPAGE,
	    "the last band should end at HUGEPAGE");

	/*
	 * Booting builds the layout but creates no shards: one set per band
	 * with shards, extended over the bands without shards above it, ending
	 * at the largest usable size the HPA serves.
	 */
	struct {
		unsigned nshards[HPA_SHARD_SET_NBANDS];
		size_t   slab_max_alloc;
	} cases[] = {
	    /* Every band starts its own set. */
	    {{1, 2, 3, 4, 5, 6, 7, 8, 9}, HUGEPAGE},
	    /* One set for every size. */
	    {{4}, HUGEPAGE},
	    /* Bands without shards join the set of the band below. */
	    {{4, 0, 2, 0, 0, 1, 0, 0, 3}, HUGEPAGE},
	    /* Large sizes get sets while their extents fit slab_max_alloc. */
	    {{4, 0, 2, 0, 0, 1, 0, 0, 3}, 64 * 1024},
	    {{4, 0, 2, 0, 0, 1, 0, 0, 3}, 100 * 1024},
	    /* Only small sizes get sets until a large extent fits. */
	    {{4, 0, 2, 0, 0, 1, 0, 0, 3}, PAGE},
	    {{4, 0, 2, 0, 0, 1, 0, 0, 3}, SC_SMALL_MAXCLASS + sz_large_pad / 2},
	};
	tsdn_t      *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t *rs = real_sets_create(tsdn);
	for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		hpa_shard_sets_config_t config;
		memset(&config, 0, sizeof(config));
		config.mode = hpa_shard_sets_mode_fixed;
		memcpy(config.nshards, cases[c].nshards,
		    sizeof(config.nshards));
		hpa_shard_opts_t opts = opt_hpa_opts;
		opts.slab_max_alloc = cases[c].slab_max_alloc;

		hpa_shard_sets_t sets;
		memset(&sets, 0, sizeof(sets));
		assert_false(hpa_shard_sets_boot(tsdn, &sets, rs->base,
		    &rs->central, &rs->emap, &rs->edata_cache, &config, &opts,
		    &opt_hpa_sec_opts), "case %u: booting failed", c);
		expect_layout(&sets, &config, opts.slab_max_alloc);
	}
	real_sets_destroy(tsdn, rs);
}
TEST_END

TEST_BEGIN(test_lazy_init) {
	test_skip_if(!hpa_supported());

	/*
	 * Unlike the tests above, this constructs real shards: picking the same
	 * slot in two sets must create a shard for each set, publish it in that
	 * slot, and record it as the owner of the pageslabs it allocates from.
	 */
	tsdn_t     *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t *rs = real_sets_create(tsdn);
	hpa_shard_sets_t *sets = &rs->sets;
	for (unsigned i = 0; i < 2; i++) {
		for (unsigned j = 0; j < sets->sets[i].nshards; j++) {
			expect_ptr_null(atomic_load_p(&sets->sets[i].shards[j],
			    ATOMIC_ACQUIRE),
			    "set %u: slot %u should start empty", i, j);
		}
	}

	unsigned     slot = 2;
	hpa_shard_t *shards[2];
	for (unsigned i = 0; i < 2; i++) {
		shards[i] = hpa_shard_choose(tsdn, &sets->sets[i], slot);
		assert_ptr_not_null(shards[i], "set %u: lazy init failed", i);
		expect_ptr_eq(atomic_load_p(&sets->sets[i].shards[slot],
		    ATOMIC_ACQUIRE), shards[i],
		    "set %u: the shard should be in its slot", i);

		bool     deferred_work_generated = false;
		edata_t *edata = hpa_alloc(tsdn, shards[i], PAGE, PAGE,
		    /* zero */ false, /* guarded */ false,
		    /* frequent_reuse */ false, &deferred_work_generated);
		assert_ptr_not_null(edata, "set %u: hpa_alloc failed", i);
		expect_ptr_eq(hpdata_shard_get(edata_ps_get(edata)), shards[i],
		    "set %u: the pageslab should record its shard", i);
		hpa_dalloc(tsdn, shards[i], edata, &deferred_work_generated);
	}
	expect_ptr_ne(shards[0], shards[1], "each set should own its shards");

	real_sets_destroy(tsdn, rs);
}
TEST_END

TEST_BEGIN(test_fork_hooks) {
	test_skip_if(!hpa_supported());

	/*
	 * The fork hooks must lock init_mtx before any shard lock (witness
	 * checks the rank order in debug builds) and must reach every
	 * initialized shard, but skip empty slots.
	 */
	tsd_t      *tsd = tsd_fetch();
	tsdn_t     *tsdn = tsd_tsdn(tsd);
	real_sets_t *rs = real_sets_create(tsdn);
	hpa_shard_sets_t *sets = &rs->sets;

	/* Leave some slots empty: slots 0 and 3 in set 0, slot 1 in set 1. */
	hpa_shard_t *live[3];
	live[0] = hpa_shard_choose(tsdn, &sets->sets[0], 0);
	live[1] = hpa_shard_choose(tsdn, &sets->sets[0], 3);
	live[2] = hpa_shard_choose(tsdn, &sets->sets[1], 1);
	for (unsigned k = 0; k < 3; k++) {
		assert_ptr_not_null(live[k], "lazy init failed");
	}

	/* As _malloc_prefork() does, relax same-rank checks while forking. */
	witness_prefork(tsd_witness_tsdp_get(tsd));
	hpa_shard_sets_prefork2(tsdn, sets);
	hpa_shard_sets_prefork3(tsdn, sets);
	hpa_shard_sets_prefork4(tsdn, sets);

	for (unsigned i = 0; i < sets->nsets; i++) {
		malloc_mutex_assert_owner(tsdn, &sets->sets[i].init_mtx);
	}
	for (unsigned k = 0; k < 3; k++) {
		malloc_mutex_assert_owner(tsdn, &live[k]->mtx);
		malloc_mutex_assert_owner(tsdn, &live[k]->grow_mtx);
		if (sec_is_used(&live[k]->sec)) {
			malloc_mutex_assert_owner(
			    tsdn, &live[k]->sec.bins[0].mtx);
		}
	}

	hpa_shard_sets_postfork_parent(tsdn, sets);
	witness_postfork_parent(tsd_witness_tsdp_get(tsd));

	/* Everything is released: lazy init and lookup still work. */
	expect_ptr_eq(hpa_shard_choose(tsdn, &sets->sets[0], 0), live[0],
	    "an existing shard should still be returned");
	hpa_shard_t *fresh = hpa_shard_choose(tsdn, &sets->sets[1], 2);
	expect_ptr_not_null(fresh, "lazy init should work after the hooks");
	expect_ptr_eq(atomic_load_p(&sets->sets[1].shards[2], ATOMIC_ACQUIRE),
	    fresh, "the new shard should be published");

	real_sets_destroy(tsdn, rs);
}
TEST_END

TEST_BEGIN(test_pick_by_affinity) {
	/*
	 * With the arena index as the affinity, one set spanning all sizes with
	 * one shard per arena reproduces the per-arena layout: arena i always
	 * gets shard i.  Arenas past the slot count wrap around.
	 */
	hpa_shard_sets_t sets;
	unsigned         narenas = 10;
	size_t           bounds[] = {HUGEPAGE};
	unsigned         nshards[] = {narenas};
	shard_sets_init(&sets, 1, bounds, nshards);

	for (unsigned arena = 0; arena < narenas; arena++) {
		for (size_t size = 8; size <= HUGEPAGE; size *= 2) {
			expect_u_eq(route_to_test_shard(&sets, size, arena),
			    arena, "arena %u, size %zu: must route to shard %u",
			    arena, size, arena);
		}
		expect_u_eq(route_to_test_shard(&sets, PAGE, narenas + arena),
		    arena, "arena %u should share shard %u", narenas + arena,
		    arena);
	}
}
TEST_END

TEST_BEGIN(test_config_validate) {
	hpa_shard_sets_config_t config;
	memset(&config, 0, sizeof(config));
	expect_true(hpa_shard_sets_config_validate(&config, HUGEPAGE),
	    "disabled config should not validate for boot");
	config.mode = hpa_shard_sets_mode_fixed;
	config.nshards[0] = 4;
	expect_false(hpa_shard_sets_config_validate(&config, HUGEPAGE),
	    "one set for every size rejected");

	config.nshards[0] = 0;
	config.nshards[1] = 4;
	expect_true(hpa_shard_sets_config_validate(&config, HUGEPAGE),
	    "a first band without shards accepted");
	config.nshards[0] = 4;

	/* Every band's count is checked, not just the first. */
	config.nshards[HPA_SHARD_SET_NBANDS - 1] = HPA_MAX_SHARDS_PER_SET + 1;
	expect_true(hpa_shard_sets_config_validate(&config, HUGEPAGE),
	    "a band with more shards than slots accepted");
	config.nshards[HPA_SHARD_SET_NBANDS - 1] = HPA_MAX_SHARDS_PER_SET;
	expect_false(hpa_shard_sets_config_validate(&config, HUGEPAGE),
	    "a band with as many shards as slots rejected");

	/* The bands must cover every usable size the HPA serves. */
	expect_false(hpa_shard_sets_config_validate(
	    &config, HUGEPAGE + sz_large_pad),
	    "large sizes up to the last band rejected");
	expect_true(hpa_shard_sets_config_validate(
	    &config, HUGEPAGE + sz_large_pad + PAGE),
	    "a large size above the last band accepted");
}
TEST_END

#define STATS_NMUTEXES mutex_prof_num_hpa_shard_mutexes

TEST_BEGIN(test_stats_without_shards) {
	test_skip_if(!hpa_supported());

	/*
	 * Booted sets whose slots are all still empty, and a zeroed container
	 * like the process-wide sets before boot: no slot has a shard to read,
	 * to count dirty pages of, or to reset.
	 */
	tsdn_t      *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t *rs = real_sets_create(tsdn);
	for (unsigned i = 0; i < rs->sets.nsets; i++) {
		for (unsigned j = 0; j < rs->sets.sets[i].nshards; j++) {
			hpa_shard_stats_t stats, stats_before;
			mutex_prof_data_t data[STATS_NMUTEXES];
			mutex_prof_data_t data_before[STATS_NMUTEXES];
			memset(&stats, 0x5a, sizeof(stats));
			stats_before = stats;
			memset(data, 0x5a, sizeof(data));
			memcpy(data_before, data, sizeof(data));
			expect_true(hpa_shard_set_shard_stats_merge(tsdn,
			                &rs->sets.sets[i], j, &stats, data),
			    "set %u, slot %u should have no shard", i, j);
			expect_d_eq(
			    memcmp(&stats, &stats_before, sizeof(stats)), 0,
			    "set %u, slot %u: stats changed", i, j);
			expect_d_eq(memcmp(data, data_before, sizeof(data)), 0,
			    "set %u, slot %u: mutex data changed", i, j);
		}
	}

	hpa_shard_sets_t unbooted;
	memset(&unbooted, 0, sizeof(unbooted));
	hpa_shard_sets_t *cases[] = {&rs->sets, &unbooted};
	for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		expect_zu_eq(hpa_shard_sets_ndirty(cases[c]), 0,
		    "case %u: no shard, no dirty pages", c);
		hpa_shard_sets_mtx_stats_reset(tsdn, cases[c]);
	}
	real_sets_destroy(tsdn, rs);
}
TEST_END

/*
 * hpa_shard_sets is off here, so malloc_init boots no process-wide sets, and
 * ctl, which records them when it initializes, reports none.
 */
TEST_BEGIN(test_stats_unbooted) {
	test_skip_if(!config_stats);
	test_skip_if(hpa_shard_sets_global.initialized);

	uint64_t epoch = 1;
	expect_d_eq(mallctl("epoch", NULL, NULL, &epoch, sizeof(epoch)), 0,
	    "Unexpected mallctl() failure");
	unsigned nsets;
	size_t   sz = sizeof(nsets);
	expect_d_eq(mallctl("stats.nhpa_shard_sets", &nsets, &sz, NULL, 0), 0,
	    "Unexpected mallctl() failure");
	expect_u_eq(nsets, 0, "no sets should be reported");
	unsigned nshards;
	sz = sizeof(nshards);
	expect_d_eq(
	    mallctl("stats.hpa_shard_sets.0.nshards", &nshards, &sz, NULL, 0),
	    ENOENT, "set 0 should not exist");
}
TEST_END

static bool
test_hugify_noop(void *ptr, size_t size, bool sync) {
	(void)ptr;
	(void)size;
	(void)sync;
	return false;
}

static void
test_dehugify_noop(void *ptr, size_t size) {
	(void)ptr;
	(void)size;
}

static hpa_shard_opts_t
shared_dirty_default_opts(void) {
	hpa_shard_opts_t opts = opt_hpa_opts;
	opts.slab_max_alloc = HUGEPAGE;
	opts.dirty_mult = FXP_INIT_PERCENT(25);
	opts.deferral_allowed = false;
	opts.min_purge_interval_ms = 0;
	opts.purge_threshold = PAGE;
	opts.hugify_style = hpa_hugify_style_none;
	opts.hugify_delay_ms = 0;
	opts.hugify_sync = false;
	opts.hugification_threshold = HUGEPAGE;
	return opts;
}

static bool
shared_dirty_sets_boot(tsdn_t *tsdn, real_sets_t **rs_out,
    hpa_central_t *central, hpa_shard_sets_t *sets,
    const hpa_shard_opts_t *opts, hpa_shard_t **s0, hpa_shard_t **s1) {
	bool old_start_huge = opt_experimental_hpa_start_huge_if_thp_always;
	opt_experimental_hpa_start_huge_if_thp_always = false;

	real_sets_t *rs = real_sets_create(tsdn);
	*rs_out = rs;
	if (central != NULL) {
		hpa_hooks_t hooks = hpa_hooks_default;
		hooks.hugify = &test_hugify_noop;
		hooks.dehugify = &test_dehugify_noop;
		assert_false(hpa_central_init(central, rs->base, &hooks), "");
	} else {
		central = &rs->central;
	}

	hpa_shard_sets_config_t config;
	memset(&config, 0, sizeof(config));
	config.mode = hpa_shard_sets_mode_fixed;
	config.nshards[0] = 1;
	config.nshards[1] = 1;

	sec_opts_t sec_opts = {0};
	sec_opts.nshards = 0;

	memset(sets, 0, sizeof(*sets));
	assert_false(hpa_shard_sets_boot(tsdn, sets, rs->base, central,
	    &rs->emap, &rs->edata_cache, &config, opts, &sec_opts),
	    "hpa_shard_sets_boot failed");
	*s0 = hpa_shard_choose(tsdn, &sets->sets[0], 0);
	*s1 = hpa_shard_choose(tsdn, &sets->sets[1], 0);
	assert_ptr_not_null(*s0, "");
	assert_ptr_not_null(*s1, "");
	return old_start_huge;
}

static void
shared_dirty_sets_destroy(tsdn_t *tsdn, real_sets_t *rs, hpa_shard_sets_t *sets,
    hpa_shard_t *s0, hpa_shard_t *s1, bool old_start_huge) {
	hpa_shard_destroy(tsdn, s0);
	hpa_shard_destroy(tsdn, s1);
	expect_zu_eq(
	    atomic_load_zu(&sets->shared_dirty.total_nactive, ATOMIC_RELAXED),
	    0, "");
	expect_zu_eq(
	    atomic_load_zu(&sets->shared_dirty.total_ndirty, ATOMIC_RELAXED), 0,
	    "");
	real_sets_destroy(tsdn, rs);
	opt_experimental_hpa_start_huge_if_thp_always = old_start_huge;
}

static void
test_hpa_alloc_n(tsdn_t *tsdn, hpa_shard_t *shard, size_t size, edata_t **out,
    unsigned n) {
	bool deferred = false;
	for (unsigned i = 0; i < n; i++) {
		out[i] = hpa_alloc(
		    tsdn, shard, size, PAGE, false, false, false, &deferred);
		assert_ptr_not_null(out[i], "");
	}
}

static bool
test_hpa_dalloc_n(
    tsdn_t *tsdn, hpa_shard_t *shard, edata_t **arr, unsigned n) {
	bool deferred = false;
	for (unsigned i = 0; i < n; i++) {
		hpa_dalloc(tsdn, shard, arr[i], &deferred);
	}
	return deferred;
}

static hpa_shard_nonderived_stats_t
shard_nonderived_stats(tsdn_t *tsdn, hpa_shard_t *shard) {
	hpa_shard_stats_t st;
	memset(&st, 0, sizeof(st));
	hpa_shard_stats_merge(tsdn, shard, &st);
	return st.nonderived_stats;
}

TEST_BEGIN(test_shared_dirty_budget_gate) {
	test_skip_if(!hpa_supported());

	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t     *rs;
	hpa_shard_opts_t opts = shared_dirty_default_opts();
	hpa_shard_sets_t sets;
	hpa_shard_t     *s0, *s1;
	bool old_start_huge = shared_dirty_sets_boot(
	    tsdn, &rs, NULL, &sets, &opts, &s0, &s1);

	edata_t *e0[16], *e1[8];
	test_hpa_alloc_n(tsdn, s0, PAGE, e0, 16);
	test_hpa_alloc_n(tsdn, s1, PAGE, e1, 8);

	/* s1 locally 4 > 1, but aggregate 4 <= 5: borrow s0's headroom. */
	test_hpa_dalloc_n(tsdn, s1, e1, 4);
	expect_u64_eq(shard_nonderived_stats(tsdn, s1).npurges, 0,
	    "s1 should not purge while aggregate dirty <= aggregate budget");
	expect_zu_eq(hpa_shard_sets_ndirty(&sets), 4, "");

	/* One more free in s1 pushes aggregate to 5 > 4: s1 purges inline. */
	test_hpa_dalloc_n(tsdn, s1, &e1[4], 1);
	expect_u64_eq(shard_nonderived_stats(tsdn, s1).npurges, 5,
	    "s1 should purge once aggregate dirty exceeds aggregate budget");

	test_hpa_dalloc_n(tsdn, s1, &e1[5], 3);
	test_hpa_dalloc_n(tsdn, s0, e0, 16);
	shared_dirty_sets_destroy(tsdn, rs, &sets, s0, s1, old_start_huge);
}
TEST_END

TEST_BEGIN(test_shared_dirty_deferred_notification) {
	test_skip_if(!hpa_supported());

	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t     *rs;
	hpa_shard_opts_t opts = shared_dirty_default_opts();
	opts.deferral_allowed = true;
	hpa_shard_sets_t sets;
	hpa_shard_t     *s0, *s1;
	bool old_start_huge = shared_dirty_sets_boot(
	    tsdn, &rs, NULL, &sets, &opts, &s0, &s1);

	edata_t *e0[16], *e1[8];
	test_hpa_alloc_n(tsdn, s0, PAGE, e0, 16);
	test_hpa_alloc_n(tsdn, s1, PAGE, e1, 8);
	expect_false(test_hpa_dalloc_n(tsdn, s1, e1, 4), "");

	/* Quiet s0 (15/1 <= 3) pushes aggregate to 19/5 > 4; s1 needs purge. */
	expect_true(test_hpa_dalloc_n(tsdn, s0, &e0[15], 1),
	    "quiet shard free exceeding aggregate budget must signal work");
	expect_u64_eq(hpa_time_until_deferred_work(tsdn, s0), DEFERRED_WORK_MAX,
	    "");
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    DEFERRED_WORK_MIN, "");

	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u64_eq(shard_nonderived_stats(tsdn, s0).npurges, 0, "");
	expect_u64_eq(shard_nonderived_stats(tsdn, s1).npurges, 4, "");
	expect_zu_eq(
	    atomic_load_zu(&sets.shared_dirty.total_ndirty, ATOMIC_RELAXED), 1,
	    "");
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    DEFERRED_WORK_MAX, "");

	test_hpa_dalloc_n(tsdn, s1, &e1[4], 4);
	test_hpa_dalloc_n(tsdn, s0, e0, 15);
	shared_dirty_sets_destroy(tsdn, rs, &sets, s0, s1, old_start_huge);
}
TEST_END

TEST_BEGIN(test_shared_dirty_hugify_gate) {
	test_skip_if(!hpa_supported());
	test_skip_if(HUGEPAGE_PAGES < 4);

	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t     *rs;
	size_t           chunk = HUGEPAGE / 4;
	hpa_shard_opts_t opts = shared_dirty_default_opts();
	opts.deferral_allowed = true;
	opts.hugify_style = hpa_hugify_style_lazy;
	opts.hugify_sync = true;
	opts.hugification_threshold = 3 * chunk;

	hpa_central_t    central;
	hpa_shard_sets_t sets;
	hpa_shard_t     *s0, *s1;
	bool old_start_huge = shared_dirty_sets_boot(
	    tsdn, &rs, &central, &sets, &opts, &s0, &s1);

	edata_t *e0, *e1a[3], *e1b[3], *e1a_fill;
	test_hpa_alloc_n(tsdn, s0, chunk, &e0, 1);
	/* Case (a): borrow s0's headroom to hugify without purging. */
	test_hpa_alloc_n(tsdn, s1, chunk, e1a, 3);
	hpa_shard_do_deferred_work(tsdn, s1);
	hpa_shard_nonderived_stats_t st1 = shard_nonderived_stats(tsdn, s1);
	expect_u64_eq(st1.nhugifies, 1,
	    "s1 should hugify using aggregate dirty headroom");
	expect_u64_eq(st1.npurges, 0, "");

	/* Case (b): g_dirty + nretained > g_max purges slab 1 to unblock slab 2. */
	test_hpa_alloc_n(tsdn, s1, chunk, &e1a_fill, 1);
	test_hpa_alloc_n(tsdn, s1, chunk, e1b, 3);
	test_hpa_dalloc_n(tsdn, s1, &e1a_fill, 1);
	hpa_shard_do_deferred_work(tsdn, s1);
	st1 = shard_nonderived_stats(tsdn, s1);
	expect_u64_gt(st1.npurges, 0,
	    "s1 should purge to unblock hugification");
	expect_u64_eq(st1.nhugifies, 2,
	    "slab 2 should hugify once dirty pages are purged");

	test_hpa_dalloc_n(tsdn, s1, e1b, 3);
	test_hpa_dalloc_n(tsdn, s1, e1a, 3);
	test_hpa_dalloc_n(tsdn, s0, &e0, 1);
	shared_dirty_sets_destroy(tsdn, rs, &sets, s0, s1, old_start_huge);
}
TEST_END

static uint64_t test_dynamic_now_ms;

static void
test_dynamic_curtime(nstime_t *r_time, bool first_reading) {
	(void)first_reading;
	nstime_init(r_time, test_dynamic_now_ms * KQU(1000000));
}

static uint64_t
test_dynamic_ms_since(nstime_t *past_time) {
	return test_dynamic_now_ms - (nstime_ns(past_time) / KQU(1000000));
}

static void
dynamic_test_sets_boot(tsdn_t *tsdn, real_sets_t *rs, hpa_central_t *central,
    hpa_shard_sets_t *sets, unsigned narenas) {
	hpa_shard_sets_config_t config;
	memset(&config, 0, sizeof(config));
	config.mode = hpa_shard_sets_mode_auto;
	hpa_shard_sets_config_resolve(&config, narenas, 64 * 1024);
	expect_d_eq(config.mode, hpa_shard_sets_mode_auto, "");
	for (unsigned i = 0; i < 4; i++) {
		expect_u_eq(config.nshards[i], narenas, "");
	}

	hpa_shard_opts_t opts = opt_hpa_opts;
	opts.slab_max_alloc = 64 * 1024;
	opts.dirty_mult = (fxp_t)-1;
	opts.hugify_style = hpa_hugify_style_none;
	opts.deferral_allowed = true;
	sec_opts_t sec_opts = {0};

	test_dynamic_now_ms = 1000;
	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.curtime = &test_dynamic_curtime;
	hooks.ms_since = &test_dynamic_ms_since;
	assert_false(hpa_central_init(central, rs->base, &hooks), "");

	memset(sets, 0, sizeof(*sets));
	assert_false(hpa_shard_sets_boot(tsdn, sets, rs->base, central,
	    &rs->emap, &rs->edata_cache, &config, &opts, &sec_opts), "");
	expect_u_eq(sets->nsets, 4, "auto should boot 4 size bands");
}

TEST_BEGIN(test_dynamic_resize) {
	test_skip_if(!hpa_supported());

	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t     *rs = real_sets_create(tsdn);
	hpa_central_t    central;
	hpa_shard_sets_t sets;
	dynamic_test_sets_boot(tsdn, rs, &central, &sets, 4);

	hpa_shard_set_t *set = &sets.sets[0];
	expect_u_eq(hpa_shard_set_active_nshards(set), 1,
	    "dynamic set should start with 1 active shard");

	/* Idle at active == 1 with no contention: sleep indefinitely. */
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    DEFERRED_WORK_MAX,
	    "idle dynamic set at 1 shard must not request periodic wakeups");

	hpa_shard_t *s0 = hpa_shard_choose(tsdn, set, 0);
	assert_ptr_not_null(s0, "");
	expect_ptr_eq(hpa_shard_choose(tsdn, set, 1), s0,
	    "all affinities route to shard 0 while active == 1");

	/* First contention before last_check is armed requests prompt arming. */
	s0->nlock_ops = 5000;
	s0->nlock_contended = 4000;
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    DEFERRED_WORK_MIN,
	    "unarmed contended set should arm last_check promptly");

	/* First deferred tick initializes last_check and discards boot ops. */
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u64_eq(s0->nlock_ops, 0, "boot ops should be discarded");
	expect_u64_eq(s0->nlock_contended, 0, "");
	expect_u_eq(hpa_shard_set_active_nshards(set), 1, "");

	/* Contention requests wake at remaining interval (10s - 3s = 7s). */
	s0->nlock_ops = 2000;
	s0->nlock_contended = 1400;
	test_dynamic_now_ms += 3000;
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    7000 * KQU(1000000),
	    "should report exact remaining time until next resize check");
	test_dynamic_now_ms += 7000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u_eq(hpa_shard_set_active_nshards(set), 1,
	    "1 contended interval must not grow");

	/* Second consecutive contended interval still below 3-streak. */
	s0->nlock_ops = 2000;
	s0->nlock_contended = 1400;
	test_dynamic_now_ms += 10000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u_eq(hpa_shard_set_active_nshards(set), 1,
	    "2 contended intervals must not grow");

	/* Third consecutive contended interval grows +1 (1 -> 2). */
	s0->nlock_ops = 2000;
	s0->nlock_contended = 1400;
	test_dynamic_now_ms += 10000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u_eq(hpa_shard_set_active_nshards(set), 2,
	    "3 consecutive contended intervals should grow +1");
	hpa_shard_t *s1 = hpa_shard_choose(tsdn, set, 1);
	assert_ptr_not_null(s1, "");
	expect_ptr_ne(s0, s1, "affinity 1 should now route to a second shard");

	/*
	 * Pin an allocation on s1 so s0 has lower nactive (0 < 1): soft-drain
	 * must evict s0 via route[] swap and keep s1 active.
	 */
	bool     deferred = false;
	edata_t *e1 = hpa_alloc(tsdn, s1, PAGE, PAGE, false, false, false,
	    &deferred);
	assert_ptr_not_null(e1, "");

	for (unsigned i = 0; i < 5; i++) {
		test_dynamic_now_ms += 10000;
		hpa_shard_sets_do_deferred_work(tsdn, &sets);
		expect_u_eq(hpa_shard_set_active_nshards(set), 2,
		    "below 6 quiet intervals should not shrink");
	}
	test_dynamic_now_ms += 10000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u_eq(hpa_shard_set_active_nshards(set), 1,
	    "6 quiet intervals should soft-drain -1");
	expect_ptr_eq(hpa_shard_choose(tsdn, set, 0), s1,
	    "busier shard s1 should remain active after soft-draining s0");
	expect_ptr_eq(hpa_shard_choose(tsdn, set, 1), s1, "");

	/* Back at active == 1 and quiet: returns to indefinite sleep. */
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    DEFERRED_WORK_MAX,
	    "shrunk quiet set at 1 shard should sleep indefinitely");

	/* Re-growing reuses soft-drained s0 and doubles shrink backoff (6 -> 12). */
	for (unsigned i = 0; i < 3; i++) {
		s1->nlock_ops = 2000;
		s1->nlock_contended = 1400;
		test_dynamic_now_ms += 10000;
		hpa_shard_sets_do_deferred_work(tsdn, &sets);
	}
	expect_u_eq(hpa_shard_set_active_nshards(set), 2, "");
	expect_ptr_eq(hpa_shard_choose(tsdn, set, 1), s0,
	    "re-grow should reactivate soft-drained s0");
	expect_ptr_null(atomic_load_p(&set->shards[2], ATOMIC_RELAXED),
	    "re-grow should not allocate a new slot");

	/* After re-growing soon after a shrink, 11 quiet ticks must not shrink. */
	for (unsigned i = 0; i < 11; i++) {
		test_dynamic_now_ms += 10000;
		hpa_shard_sets_do_deferred_work(tsdn, &sets);
		expect_u_eq(hpa_shard_set_active_nshards(set), 2,
		    "backed-off shrink should hold until 12 quiet intervals");
	}
	test_dynamic_now_ms += 10000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u_eq(hpa_shard_set_active_nshards(set), 1,
	    "12th quiet interval should shrink under 2x backoff");

	hpa_dalloc(tsdn, s1, e1, &deferred);
	hpa_shard_destroy(tsdn, s0);
	hpa_shard_destroy(tsdn, s1);
	real_sets_destroy(tsdn, rs);
}
TEST_END

TEST_BEGIN(test_dynamic_resize_timer_scale) {
	test_skip_if(!hpa_supported());

	tsdn_t          *tsdn = tsd_tsdn(tsd_fetch());
	real_sets_t     *rs = real_sets_create(tsdn);
	hpa_central_t    central;
	hpa_shard_sets_t sets;
	dynamic_test_sets_boot(tsdn, rs, &central, &sets, 4);

	hpa_shard_set_t *set = &sets.sets[0];
	hpa_shard_t     *s0 = hpa_shard_choose(tsdn, set, 0);
	assert_ptr_not_null(s0, "");
	hpa_shard_sets_do_deferred_work(tsdn, &sets);

	unsigned old_scale = 1;
	unsigned new_scale = 2;
	size_t   sz = sizeof(old_scale);
	assert_d_eq(mallctl("timer_scale", &old_scale, &sz, &new_scale,
	                sizeof(new_scale)),
	    0, "");

	/* With timer_scale == 2, interval is 20s: 10s leaves 10s remaining. */
	s0->nlock_ops = 2000;
	s0->nlock_contended = 1400;
	test_dynamic_now_ms += 10000;
	expect_u64_eq(hpa_shard_sets_time_until_deferred_work(tsdn, &sets),
	    10000 * KQU(1000000),
	    "timer_scale=2 should double resize interval to 20s");
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u64_eq(s0->nlock_ops, 2000,
	    "10s should not have sampled under timer_scale=2");

	/* Reaching 20s samples interval 1, and two more 20s intervals grow. */
	test_dynamic_now_ms += 10000;
	hpa_shard_sets_do_deferred_work(tsdn, &sets);
	expect_u64_eq(s0->nlock_ops, 0, "20s should sample under timer_scale=2");
	expect_u_eq(hpa_shard_set_active_nshards(set), 1, "");

	for (unsigned i = 0; i < 2; i++) {
		s0->nlock_ops = 2000;
		s0->nlock_contended = 1400;
		test_dynamic_now_ms += 20000;
		hpa_shard_sets_do_deferred_work(tsdn, &sets);
	}
	expect_u_eq(hpa_shard_set_active_nshards(set), 2,
	    "3 scaled 20s intervals should grow +1");

	assert_d_eq(mallctl("timer_scale", NULL, NULL, &old_scale,
	                sizeof(old_scale)),
	    0, "");
	hpa_shard_destroy(tsdn, s0);
	real_sets_destroy(tsdn, rs);
}
TEST_END

int
main(void) {
	return test_no_reentrancy(test_boot_layout, test_lazy_init,
	    test_fork_hooks, test_pick_by_affinity, test_config_validate,
	    test_stats_without_shards, test_stats_unbooted,
	    test_shared_dirty_budget_gate,
	    test_shared_dirty_deferred_notification,
	    test_shared_dirty_hugify_gate, test_dynamic_resize,
	    test_dynamic_resize_timer_scale);
}
