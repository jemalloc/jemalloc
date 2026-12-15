#include "jemalloc/internal/jemalloc_preamble.h"

#include "jemalloc/internal/deferral.h"
#include "jemalloc/internal/hpa_shard_set.h"

const size_t hpa_shard_set_band_max[HPA_SHARD_SET_NBANDS] = {4 * 1024, 8 * 1024,
    16 * 1024, 32 * 1024, 64 * 1024, 128 * 1024, 256 * 1024, 512 * 1024,
    HUGEPAGE};

hpa_shard_sets_t hpa_shard_sets_global;

/*
 * The largest possible usable size the HPA serves, inclusive.  Small sizes
 * up to this maximum can still go to the PAC if slab_sizes makes their slab
 * larger than the HPA supports.
 */
static size_t
hpa_shard_sets_usize_max(size_t slab_max_alloc) {
	if (slab_max_alloc < SC_SMALL_MAXCLASS + sz_large_pad) {
		return SC_SMALL_MAXCLASS;
	}
	assert(slab_max_alloc > sz_large_pad);
	return slab_max_alloc - sz_large_pad;
}

/* Dynamic auto-sizing defaults: 4 size bands, conservative contention policy. */
#define HPA_SHARD_SET_AUTO_NBANDS        4
#define HPA_SHARD_SET_RESIZE_INTERVAL_MS 10000
#define HPA_SHARD_SET_RESIZE_MIN_OPS     1000
#define HPA_SHARD_SET_GROW_PCT           60
#define HPA_SHARD_SET_GROW_STREAK        3
#define HPA_SHARD_SET_SHRINK_PCT         10
#define HPA_SHARD_SET_SHRINK_STREAK      6
#define HPA_SHARD_SET_SHRINK_STREAK_MAX  360

static inline uint64_t
hpa_shard_set_resize_interval_ms(void) {
	return timer_scale_apply(HPA_SHARD_SET_RESIZE_INTERVAL_MS);
}

static inline uint64_t
hpa_shard_set_deferred_work_ns(uint64_t time_ms) {
	const uint64_t ns_per_ms = KQU(1000000);
	return time_ms > (DEFERRED_WORK_MAX - 1) / ns_per_ms
	    ? DEFERRED_WORK_MAX
	    : time_ms * ns_per_ms;
}

void
hpa_shard_sets_config_resolve(hpa_shard_sets_config_t *config,
    unsigned narenas, size_t slab_max_alloc) {
	if (config->mode != hpa_shard_sets_mode_auto) {
		return;
	}
	memset(config->nshards, 0, sizeof(config->nshards));
	unsigned cap = narenas > 0 ? narenas : 1;
	if (cap > HPA_MAX_SHARDS_PER_SET) {
		cap = HPA_MAX_SHARDS_PER_SET;
	}
	config->nshards[0] = cap;
	for (unsigned band = 1;
	     band < HPA_SHARD_SET_AUTO_NBANDS && band < HPA_SHARD_SET_NBANDS;
	     band++) {
		if (hpa_shard_set_band_max[band - 1] < slab_max_alloc) {
			config->nshards[band] = cap;
		}
	}
}

/*
 * Returns true if the configuration cannot be used, without printing; the
 * caller decides how to report it.
 */
bool
hpa_shard_sets_config_validate(
    const hpa_shard_sets_config_t *config, size_t slab_max_alloc) {
	if (!hpa_shard_sets_config_enabled(config)) {
		return true;
	}
	/* The first band has no band below it to join. */
	if (config->nshards[0] == 0) {
		return true;
	}
	for (unsigned i = 0; i < HPA_SHARD_SET_NBANDS; i++) {
		/* A set cannot have more than HPA_MAX_SHARDS_PER_SET shards. */
		if (config->nshards[i] > HPA_MAX_SHARDS_PER_SET) {
			return true;
		}
	}
	/*
	 * Sizes the HPA serves above the last band would have no shard set,
	 * and pa_alloc() would silently fall through to the PAC.
	 */
	if (hpa_shard_sets_usize_max(slab_max_alloc)
	    > hpa_shard_set_band_max[HPA_SHARD_SET_NBANDS - 1]) {
		return true;
	}
	return false;
}

/*
 * Returns the first set whose allocation-size bound covers usize, or NULL if
 * usize is above the last bound.
 */
hpa_shard_set_t *
hpa_shard_sets_lookup(hpa_shard_sets_t *sets, size_t usize) {
	assert(sets->initialized);
	assert(usize > 0);
	for (unsigned i = 0; i < sets->nsets; i++) {
		if (usize <= sets->sets[i].size_max) {
			return &sets->sets[i];
		}
	}
	return NULL;
}

/*
 * Initializes shard_set with nshards shards, none of them created yet.
 * Returns true on error.
 */
static bool
hpa_shard_set_init(tsdn_t *tsdn, hpa_shard_set_t *shard_set,
    hpa_shard_sets_t *sets, unsigned nshards, bool dynamic,
    const hpa_shard_opts_t *opts, const sec_opts_t *sec_opts) {
	shard_set->sets = sets;
	shard_set->nshards = nshards;
	shard_set->resize.enabled = dynamic;
	atomic_store_u(&shard_set->resize.active_nshards,
	    dynamic ? 1 : nshards, ATOMIC_RELAXED);
	shard_set->resize.route = NULL;
	nstime_init_zero(&shard_set->resize.last_check);
	shard_set->resize.grow_streak = 0;
	shard_set->resize.shrink_streak = 0;
	shard_set->resize.shrink_required_streak = HPA_SHARD_SET_SHRINK_STREAK;
	shard_set->resize.ticks_since_shrink = UINT_MAX;
	shard_set->opts = *opts;
	shard_set->sec_opts = *sec_opts;
	shard_set->shards = (atomic_p_t *)base_alloc(
	    tsdn, sets->base, nshards * sizeof(atomic_p_t), CACHELINE);
	if (shard_set->shards == NULL) {
		return true;
	}
	for (unsigned i = 0; i < nshards; i++) {
		atomic_store_p(&shard_set->shards[i], NULL, ATOMIC_RELAXED);
	}
	if (dynamic) {
		shard_set->resize.route = (atomic_u_t *)base_alloc(
		    tsdn, sets->base, nshards * sizeof(atomic_u_t), CACHELINE);
		if (shard_set->resize.route == NULL) {
			return true;
		}
		for (unsigned i = 0; i < nshards; i++) {
			atomic_store_u(
			    &shard_set->resize.route[i], i, ATOMIC_RELAXED);
		}
	}
	return malloc_mutex_init(&shard_set->init_mtx, "hpa_shard_set_init",
	    WITNESS_RANK_HPA_SHARD_SET, malloc_mutex_rank_exclusive);
}

bool
hpa_shard_sets_boot(tsdn_t *tsdn, hpa_shard_sets_t *sets, base_t *base,
    hpa_central_t *central, emap_t *emap, edata_cache_t *edata_cache,
    const hpa_shard_sets_config_t *config, const hpa_shard_opts_t *opts,
    const sec_opts_t *sec_opts) {
	assert(!sets->initialized);
	assert(hpa_supported());

	if (hpa_shard_sets_config_validate(config, opts->slab_max_alloc)) {
		return true;
	}

	/*
	 * nsets stays 0 until every set is built, so a failed boot leaves no
	 * half-built set for the fork hooks or lookup to touch.  Shard pointer
	 * arrays already taken from base are reclaimed only with the base.
	 */
	memset(sets, 0, sizeof(*sets));
	sets->base = base;
	sets->central = central;
	sets->emap = emap;
	sets->edata_cache = edata_cache;
	hpa_shared_dirty_init(&sets->shared_dirty);

	/*
	 * Bands that start above the largest usable size the HPA serves need no
	 * set, and the last set ends at that size.
	 */
	size_t   usize_max = hpa_shard_sets_usize_max(opts->slab_max_alloc);
	unsigned nsets = 0;
	size_t   band_min = 1;
	for (unsigned i = 0; i < HPA_SHARD_SET_NBANDS && band_min <= usize_max;
	    i++) {
		size_t band_max = hpa_shard_set_band_max[i];
		assert(band_max >= band_min);
		/* A band without shards joins the set of the band below. */
		if (config->nshards[i] != 0) {
			bool dynamic = (config->mode
			    == hpa_shard_sets_mode_auto);
			if (hpa_shard_set_init(tsdn, &sets->sets[nsets], sets,
			        config->nshards[i], dynamic, opts, sec_opts)) {
				return true;
			}
			nsets++;
		}
		assert(nsets > 0);
		sets->sets[nsets - 1].size_max = band_max < usize_max
		    ? band_max
		    : usize_max;
		band_min = band_max + 1;
	}

	sets->nsets = nsets;
	sets->initialized = true;
	return false;
}

hpa_shard_t *
hpa_shard_choose_hard(
    tsdn_t *tsdn, hpa_shard_set_t *shard_set, unsigned affinity) {
	assert(shard_set->nshards > 0);

	malloc_mutex_lock(tsdn, &shard_set->init_mtx);
	unsigned     idx = hpa_shard_set_slot_pick(shard_set, affinity);
	hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
	    &shard_set->shards[idx], ATOMIC_RELAXED);
	if (shard == NULL) {
		hpa_shard_sets_t *sets = shard_set->sets;
		shard = (hpa_shard_t *)base_alloc(tsdn, sets->base,
		    sizeof(hpa_shard_t), CACHELINE);
		if (shard == NULL || hpa_shard_init(tsdn, shard, sets->central,
		        sets->emap, sets->base, sets->edata_cache, idx,
		        &shard_set->opts, &shard_set->sec_opts)) {
			shard = NULL;
		} else {
			shard->shared_dirty = &sets->shared_dirty;
			atomic_store_p(&shard_set->shards[idx], shard,
			    ATOMIC_RELEASE);
		}
	}
	malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
	return shard;
}

typedef void (*hpa_shard_sets_shard_cb_t)(tsdn_t *, hpa_shard_t *);

/* Calls cb on every initialized shard of every set. */
static void
hpa_shard_sets_for_each_shard(
    tsdn_t *tsdn, hpa_shard_sets_t *sets, hpa_shard_sets_shard_cb_t cb) {
	for (unsigned i = 0; i < sets->nsets; i++) {
		hpa_shard_set_t *shard_set = &sets->sets[i];
		for (unsigned j = 0; j < shard_set->nshards; j++) {
			hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
			    &shard_set->shards[j], ATOMIC_ACQUIRE);
			if (shard != NULL) {
				cb(tsdn, shard);
			}
		}
	}
}

void
hpa_shard_sets_prefork2(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	for (unsigned i = 0; i < sets->nsets; i++) {
		malloc_mutex_prefork(tsdn, &sets->sets[i].init_mtx);
	}
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_prefork2);
}

void
hpa_shard_sets_prefork3(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_prefork3);
}

void
hpa_shard_sets_prefork4(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_prefork4);
}

void
hpa_shard_sets_postfork_parent(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_postfork_parent);
	for (unsigned i = sets->nsets; i-- > 0;) {
		malloc_mutex_postfork_parent(tsdn, &sets->sets[i].init_mtx);
	}
}

void
hpa_shard_sets_postfork_child(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_postfork_child);
	for (unsigned i = sets->nsets; i-- > 0;) {
		malloc_mutex_postfork_child(tsdn, &sets->sets[i].init_mtx);
		/* The child has no background threads to defer work to. */
		sets->sets[i].opts.deferral_allowed = false;
	}
}

void
hpa_shard_sets_set_deferral_allowed(
    tsdn_t *tsdn, hpa_shard_sets_t *sets, bool deferral_allowed) {
	for (unsigned i = 0; i < sets->nsets; i++) {
		hpa_shard_set_t *shard_set = &sets->sets[i];
		/* Under init_mtx, so that no shard is created with the old one. */
		malloc_mutex_lock(tsdn, &shard_set->init_mtx);
		shard_set->opts.deferral_allowed = deferral_allowed;
		for (unsigned j = 0; j < shard_set->nshards; j++) {
			hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
			    &shard_set->shards[j], ATOMIC_ACQUIRE);
			if (shard != NULL) {
				hpa_shard_set_deferral_allowed(
				    tsdn, shard, deferral_allowed);
			}
		}
		malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
	}
}

/*
 * init_mtx-locked accessors for resize state.  Writers are serialized by
 * init_mtx, so relaxed loads/stores suffice until active_nshards is published
 * with ATOMIC_RELEASE.
 */
static inline unsigned
resize_active_get_locked(tsdn_t *tsdn, const hpa_shard_set_t *shard_set) {
	malloc_mutex_assert_owner(tsdn, (malloc_mutex_t *)&shard_set->init_mtx);
	return atomic_load_u(&shard_set->resize.active_nshards, ATOMIC_RELAXED);
}

static inline unsigned
resize_route_get_locked(
    tsdn_t *tsdn, const hpa_shard_set_t *shard_set, unsigned pos) {
	malloc_mutex_assert_owner(tsdn, (malloc_mutex_t *)&shard_set->init_mtx);
	return atomic_load_u(&shard_set->resize.route[pos], ATOMIC_RELAXED);
}

static inline void
resize_route_set_locked(
    tsdn_t *tsdn, hpa_shard_set_t *shard_set, unsigned pos, unsigned slot) {
	malloc_mutex_assert_owner(tsdn, &shard_set->init_mtx);
	atomic_store_u(&shard_set->resize.route[pos], slot, ATOMIC_RELAXED);
}

static inline hpa_shard_t *
resize_shard_get_locked(
    tsdn_t *tsdn, const hpa_shard_set_t *shard_set, unsigned slot) {
	malloc_mutex_assert_owner(tsdn, (malloc_mutex_t *)&shard_set->init_mtx);
	return (hpa_shard_t *)atomic_load_p(
	    &shard_set->shards[slot], ATOMIC_RELAXED);
}

typedef struct hpa_shard_set_sample_s hpa_shard_set_sample_t;
struct hpa_shard_set_sample_s {
	uint64_t ops;
	uint64_t contended;
	/* Position in route[0..active) holding the fewest active pages. */
	unsigned least_active_pos;
};

/*
 * Grow when worker lock volume is meaningful and at least GROW_PCT% of lock
 * acquisitions hit the slow path: contended / ops >= GROW_PCT / 100.
 */
static inline bool
hpa_shard_set_should_grow(const hpa_shard_set_sample_t *sample) {
	return sample->ops >= HPA_SHARD_SET_RESIZE_MIN_OPS
	    && sample->contended * 100 >= HPA_SHARD_SET_GROW_PCT * sample->ops;
}

/*
 * Shrink when traffic is below the volume floor or at most SHRINK_PCT% of lock
 * acquisitions were contended: contended / ops <= SHRINK_PCT / 100.
 */
static inline bool
hpa_shard_set_should_shrink(const hpa_shard_set_sample_t *sample) {
	return sample->ops < HPA_SHARD_SET_RESIZE_MIN_OPS
	    || sample->contended * 100
	        <= HPA_SHARD_SET_SHRINK_PCT * sample->ops;
}

/*
 * Samples and resets per-shard lock counters across all active shards in
 * route[0..active), returning aggregate contention and the position of the
 * least-allocated shard (the best candidate to retire on shrink so the fewest
 * live pages are left soft-draining).
 */
static hpa_shard_set_sample_t
hpa_shard_set_sample_contention_locked(
    tsdn_t *tsdn, hpa_shard_set_t *shard_set, unsigned active) {
	malloc_mutex_assert_owner(tsdn, &shard_set->init_mtx);

	hpa_shard_set_sample_t sample = {0, 0, active - 1};
	size_t                 least_active_pages = SIZE_MAX;
	for (unsigned pos = 0; pos < active; pos++) {
		unsigned     slot = resize_route_get_locked(
                    tsdn, shard_set, pos);
		hpa_shard_t *shard = resize_shard_get_locked(
		    tsdn, shard_set, slot);
		if (shard == NULL) {
			sample.least_active_pos = pos;
			least_active_pages = 0;
			continue;
		}
		uint64_t shard_ops = 0;
		uint64_t shard_contended = 0;
		size_t   shard_active_pages = 0;
		hpa_shard_contention_take(tsdn, shard, &shard_ops,
		    &shard_contended, &shard_active_pages);
		sample.ops += shard_ops;
		sample.contended += shard_contended;
		if (shard_active_pages < least_active_pages) {
			least_active_pages = shard_active_pages;
			sample.least_active_pos = pos;
		}
	}
	return sample;
}

static void
hpa_shard_set_grow_locked(
    tsdn_t *tsdn, hpa_shard_set_t *shard_set, unsigned active) {
	malloc_mutex_assert_owner(tsdn, &shard_set->init_mtx);
	assert(active < shard_set->nshards);

	/*
	 * If this band re-grows soon after retiring a shard, active shards was
	 * genuinely needed (or load is oscillating); double the quiet period
	 * required before the next shrink to damp oscillation.
	 */
	unsigned req = shard_set->resize.shrink_required_streak;
	if (shard_set->resize.ticks_since_shrink
	    <= req * 2 + HPA_SHARD_SET_GROW_STREAK) {
		unsigned next = req * 2;
		if (next > HPA_SHARD_SET_SHRINK_STREAK_MAX) {
			next = HPA_SHARD_SET_SHRINK_STREAK_MAX;
		}
		shard_set->resize.shrink_required_streak = next;
	}
	atomic_store_u(
	    &shard_set->resize.active_nshards, active + 1, ATOMIC_RELEASE);
}

/*
 * Retires the shard at retire_pos from the active routing prefix by swapping it
 * to the tail (active - 1) and publishing active - 1.  New allocations stop
 * routing to the retired shard while its existing pageslabs soft-drain; a
 * future grow reactivates this slot first.
 */
static void
hpa_shard_set_retire_shard_locked(tsdn_t *tsdn, hpa_shard_set_t *shard_set,
    unsigned active, unsigned retire_pos) {
	malloc_mutex_assert_owner(tsdn, &shard_set->init_mtx);
	assert(active > 1);

	unsigned last_pos = active - 1;
	if (retire_pos != last_pos) {
		unsigned retired_slot = resize_route_get_locked(
		    tsdn, shard_set, retire_pos);
		unsigned last_slot = resize_route_get_locked(
		    tsdn, shard_set, last_pos);
		resize_route_set_locked(tsdn, shard_set, retire_pos, last_slot);
		resize_route_set_locked(tsdn, shard_set, last_pos,
		    retired_slot);
	}
	atomic_store_u(
	    &shard_set->resize.active_nshards, active - 1, ATOMIC_RELEASE);
	shard_set->resize.ticks_since_shrink = 0;
}

static void
hpa_shard_set_maybe_resize(tsdn_t *tsdn, hpa_shard_set_t *shard_set) {
	if (!shard_set->resize.enabled || shard_set->nshards <= 1) {
		return;
	}
	const hpa_hooks_t *hooks = &shard_set->sets->central->hooks;
	malloc_mutex_lock(tsdn, &shard_set->init_mtx);
	unsigned active = resize_active_get_locked(tsdn, shard_set);
	if (nstime_equals_zero(&shard_set->resize.last_check)) {
		/* Start the first sampling window cleanly, discarding boot ops. */
		(void)hpa_shard_set_sample_contention_locked(
		    tsdn, shard_set, active);
		hooks->curtime(
		    &shard_set->resize.last_check, /* first_reading */ true);
		malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
		return;
	}
	if (hooks->ms_since(&shard_set->resize.last_check)
	    < hpa_shard_set_resize_interval_ms()) {
		malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
		return;
	}
	hooks->curtime(&shard_set->resize.last_check, /* first_reading */ true);
	if (shard_set->resize.ticks_since_shrink < UINT_MAX) {
		shard_set->resize.ticks_since_shrink++;
	}

	hpa_shard_set_sample_t sample = hpa_shard_set_sample_contention_locked(
	    tsdn, shard_set, active);

	if (active < shard_set->nshards && hpa_shard_set_should_grow(&sample)) {
		shard_set->resize.shrink_streak = 0;
		if (++shard_set->resize.grow_streak
		    >= HPA_SHARD_SET_GROW_STREAK) {
			hpa_shard_set_grow_locked(tsdn, shard_set, active);
			shard_set->resize.grow_streak = 0;
		}
	} else if (active > 1 && hpa_shard_set_should_shrink(&sample)) {
		shard_set->resize.grow_streak = 0;
		if (++shard_set->resize.shrink_streak
		    >= shard_set->resize.shrink_required_streak) {
			hpa_shard_set_retire_shard_locked(
			    tsdn, shard_set, active, sample.least_active_pos);
			shard_set->resize.shrink_streak = 0;
		}
	} else {
		shard_set->resize.grow_streak = 0;
		shard_set->resize.shrink_streak = 0;
	}
	malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
}

static uint64_t
hpa_shard_set_time_until_resize(tsdn_t *tsdn, hpa_shard_set_t *shard_set) {
	if (!shard_set->resize.enabled || shard_set->nshards <= 1) {
		return DEFERRED_WORK_MAX;
	}
	const hpa_hooks_t *hooks = &shard_set->sets->central->hooks;
	malloc_mutex_lock(tsdn, &shard_set->init_mtx);
	unsigned active = resize_active_get_locked(tsdn, shard_set);
	bool     need_check = (active > 1)
	    || (shard_set->resize.grow_streak > 0);
	if (!need_check && active < shard_set->nshards) {
		for (unsigned pos = 0; pos < active; pos++) {
			unsigned slot = resize_route_get_locked(
			    tsdn, shard_set, pos);
			hpa_shard_t *shard = resize_shard_get_locked(
			    tsdn, shard_set, slot);
			if (shard != NULL
			    && hpa_shard_has_contention(tsdn, shard)) {
				need_check = true;
				break;
			}
		}
	}
	uint64_t time_ns = DEFERRED_WORK_MAX;
	if (need_check) {
		uint64_t interval_ms = hpa_shard_set_resize_interval_ms();
		if (nstime_equals_zero(&shard_set->resize.last_check)) {
			/* Arm last_check promptly on the first wake from idle. */
			time_ns = DEFERRED_WORK_MIN;
		} else {
			uint64_t elapsed_ms = hooks->ms_since(
			    &shard_set->resize.last_check);
			time_ns = elapsed_ms >= interval_ms
			    ? DEFERRED_WORK_MIN
			    : hpa_shard_set_deferred_work_ns(
			          interval_ms - elapsed_ms);
		}
	}
	malloc_mutex_unlock(tsdn, &shard_set->init_mtx);
	return time_ns;
}

void
hpa_shard_sets_do_deferred_work(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_do_deferred_work);
	for (unsigned i = 0; i < sets->nsets; i++) {
		hpa_shard_set_maybe_resize(tsdn, &sets->sets[i]);
	}
}

uint64_t
hpa_shard_sets_time_until_deferred_work(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	uint64_t time = DEFERRED_WORK_MAX;
	for (unsigned i = 0; i < sets->nsets; i++) {
		hpa_shard_set_t *shard_set = &sets->sets[i];
		uint64_t         resize_time = hpa_shard_set_time_until_resize(
                    tsdn, shard_set);
		if (resize_time == DEFERRED_WORK_MIN) {
			return resize_time;
		}
		if (resize_time < time) {
			time = resize_time;
		}
		for (unsigned j = 0; j < shard_set->nshards; j++) {
			hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
			    &shard_set->shards[j], ATOMIC_ACQUIRE);
			if (shard == NULL) {
				continue;
			}
			uint64_t shard_time = hpa_time_until_deferred_work(
			    tsdn, shard);
			if (shard_time == DEFERRED_WORK_MIN) {
				return shard_time;
			}
			if (shard_time < time) {
				time = shard_time;
			}
		}
	}
	return time;
}

void
hpa_shard_sets_flush(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(tsdn, sets, hpa_shard_flush);
}

size_t
hpa_shard_sets_ndirty(hpa_shard_sets_t *sets) {
	size_t      ndirty = 0;
	sec_stats_t sec_stats = {0};
	for (unsigned i = 0; i < sets->nsets; i++) {
		hpa_shard_set_t *shard_set = &sets->sets[i];
		for (unsigned j = 0; j < shard_set->nshards; j++) {
			hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
			    &shard_set->shards[j], ATOMIC_ACQUIRE);
			if (shard != NULL) {
				ndirty += psset_ndirty(&shard->psset);
				sec_stats_merge(
				    TSDN_NULL, &shard->sec, &sec_stats);
			}
		}
	}
	return ndirty + (sec_stats.bytes >> LG_PAGE);
}

static void
hpa_shard_sets_mtx_stats_accum(
    tsdn_t *tsdn, mutex_prof_data_t *data, malloc_mutex_t *mtx) {
	malloc_mutex_lock(tsdn, mtx);
	malloc_mutex_prof_accum(tsdn, data, mtx);
	malloc_mutex_unlock(tsdn, mtx);
}

bool
hpa_shard_set_shard_stats_merge(tsdn_t *tsdn, hpa_shard_set_t *shard_set,
    unsigned slot, hpa_shard_stats_t *stats,
    mutex_prof_data_t mutex_data[mutex_prof_num_hpa_shard_mutexes]) {
	assert(slot < shard_set->nshards);
	hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
	    &shard_set->shards[slot], ATOMIC_ACQUIRE);
	if (shard == NULL) {
		return true;
	}
	hpa_shard_stats_merge(tsdn, shard, stats);
	hpa_shard_sets_mtx_stats_accum(
	    tsdn, &mutex_data[hpa_shard_prof_mutex_hpa_shard], &shard->mtx);
	hpa_shard_sets_mtx_stats_accum(tsdn,
	    &mutex_data[hpa_shard_prof_mutex_hpa_shard_grow], &shard->grow_mtx);
	sec_mutex_stats_read(
	    tsdn, &shard->sec, &mutex_data[hpa_shard_prof_mutex_hpa_sec]);
	return false;
}

static void
hpa_shard_sets_mtx_stats_reset_shard(tsdn_t *tsdn, hpa_shard_t *shard) {
	malloc_mutex_lock(tsdn, &shard->mtx);
	malloc_mutex_prof_data_reset(tsdn, &shard->mtx);
	malloc_mutex_unlock(tsdn, &shard->mtx);
	malloc_mutex_lock(tsdn, &shard->grow_mtx);
	malloc_mutex_prof_data_reset(tsdn, &shard->grow_mtx);
	malloc_mutex_unlock(tsdn, &shard->grow_mtx);
	sec_mutex_stats_reset(tsdn, &shard->sec);
}

void
hpa_shard_sets_mtx_stats_reset(tsdn_t *tsdn, hpa_shard_sets_t *sets) {
	hpa_shard_sets_for_each_shard(
	    tsdn, sets, hpa_shard_sets_mtx_stats_reset_shard);
}
