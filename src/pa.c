#include "jemalloc/internal/jemalloc_preamble.h"

#include "jemalloc/internal/arenas_management.h"
#include "jemalloc/internal/background_thread.h"
#include "jemalloc/internal/background_thread_inlines.h"
#include "jemalloc/internal/deferral.h"
#include "jemalloc/internal/hpa.h"
#include "jemalloc/internal/hpa_shard_set.h"
#include "jemalloc/internal/pa.h"

static void
pa_nactive_add(pa_shard_t *shard, size_t add_pages) {
	atomic_fetch_add_zu(&shard->nactive, add_pages, ATOMIC_RELAXED);
}

static void
pa_nactive_sub(pa_shard_t *shard, size_t sub_pages) {
	assert(pa_shard_nactive(shard) >= sub_pages);
	atomic_fetch_sub_zu(&shard->nactive, sub_pages, ATOMIC_RELAXED);
}

bool
pa_central_init(pa_central_t *central, base_t *base, bool hpa,
    const hpa_hooks_t *hpa_hooks) {
	bool err;
	if (hpa) {
		err = hpa_central_init(&central->hpa, base, hpa_hooks);
		if (err) {
			return true;
		}
	}
	return false;
}

bool
pa_shard_init(tsdn_t *tsdn, pa_shard_t *shard, pa_central_t *central,
    emap_t *emap, base_t *base, unsigned ind, pa_shard_stats_t *stats,
    malloc_mutex_t *stats_mtx, nstime_t *cur_time,
    size_t pac_oversize_threshold, ssize_t dirty_decay_ms,
    ssize_t muzzy_decay_ms) {
	/* This will change eventually, but for now it should hold. */
	assert(base_ind_get(base) == ind);
	if (edata_cache_init(&shard->edata_cache, base)) {
		return true;
	}

	if (pac_init(tsdn, &shard->pac, base, emap, &shard->edata_cache,
	        cur_time, pac_oversize_threshold, dirty_decay_ms,
	        muzzy_decay_ms, &stats->pac_stats, stats_mtx)) {
		return true;
	}

	shard->ind = ind;

	shard->hpa = NULL;
	atomic_store_b(&shard->use_hpa, false, ATOMIC_RELAXED);

	atomic_store_zu(&shard->nactive, 0, ATOMIC_RELAXED);

	shard->stats_mtx = stats_mtx;
	shard->stats = stats;
	memset(shard->stats, 0, sizeof(*shard->stats));

	shard->central = central;
	shard->emap = emap;
	shard->base = base;

	return false;
}

bool
pa_shard_enable_own_hpa(tsdn_t *tsdn, pa_shard_t *shard,
    const hpa_shard_opts_t *hpa_opts, const sec_opts_t *hpa_sec_opts) {
	assert(shard->hpa == NULL);
	hpa_shard_t *hpa = (hpa_shard_t *)base_alloc(
	    tsdn, shard->base, sizeof(hpa_shard_t), CACHELINE);
	if (hpa == NULL || hpa_shard_init(tsdn, hpa, &shard->central->hpa,
	        shard->emap, shard->base, &shard->edata_cache, shard->ind,
	        hpa_opts, hpa_sec_opts)) {
		return true;
	}
	shard->hpa = hpa;
	/*
	 * ATOMIC_RELEASE: hpa must be initialized before use_hpa is seen on,
	 * as for arena 0 without the HPA shard sets, enabled while other
	 * threads may already allocate from it.
	 */
	atomic_store_b(&shard->use_hpa, true, ATOMIC_RELEASE);

	return false;
}

/*
 * The non-atomic hpa_shard_sets_global.initialized is safe to read: every
 * caller either sees use_hpa on first (pa_alloc()), whose ATOMIC_ACQUIRE
 * pairs with the ATOMIC_RELEASE store that turned it on after the boot; or
 * creates an arena after the boot (arena_new(), pa_shard_enable_hpa_sets(),
 * except for arena 0, set up by the booting thread); or follows HPA work on
 * an extent whose allocation saw use_hpa on (pa_shard_handle_deferred_work()).
 */
bool
pa_shard_on_hpa_sets(pa_shard_t *shard) {
	return hpa_shard_sets_global.initialized
	    && shard->ind < manual_arena_base;
}

void
pa_shard_enable_hpa_sets(pa_shard_t *shard) {
	assert(pa_shard_on_hpa_sets(shard));
	assert(shard->hpa == NULL);
	/*
	 * ATOMIC_RELEASE: the sets must be booted before use_hpa is seen on.
	 * Else a thread allocating from arena 0 before malloc_init is done
	 * could see use_hpa on and route through sets it sees only partly
	 * booted.
	 */
	atomic_store_b(&shard->use_hpa, true, ATOMIC_RELEASE);
}

void
pa_shard_disable_hpa(tsdn_t *tsdn, pa_shard_t *shard) {
	atomic_store_b(&shard->use_hpa, false, ATOMIC_RELAXED);
	if (shard->hpa != NULL) {
		hpa_shard_disable(tsdn, shard->hpa);
	}
}

void
pa_shard_reset(tsdn_t *tsdn, pa_shard_t *shard) {
	atomic_store_zu(&shard->nactive, 0, ATOMIC_RELAXED);
	pa_shard_flush(tsdn, shard, /* all */ false);
}

pa_deferred_work_t
pa_shard_flush(tsdn_t *tsdn, pa_shard_t *shard, bool all) {
	pa_deferred_work_t deferred_work_generated = 0;
	pac_sec_flush(tsdn, &shard->pac);
	if (shard->hpa != NULL && hpa_shard_flush(tsdn, shard->hpa)) {
		deferred_work_generated |= PA_DEFERRED_WORK_HPA;
	}
	if (all) {
		pac_decay_all_now(tsdn, &shard->pac, extent_state_dirty);
		if (pac_should_decay_muzzy(&shard->pac)) {
			pac_decay_all_now(tsdn, &shard->pac, extent_state_muzzy);
		}
	}
	return deferred_work_generated;
}

/*
 * ATOMIC_ACQUIRE: pairs with the ATOMIC_RELEASE stores that turn use_hpa on,
 * so that seeing it on also shows the HPA state they published.
 */
static bool
pa_shard_uses_hpa(pa_shard_t *shard) {
	return atomic_load_b(&shard->use_hpa, ATOMIC_ACQUIRE);
}

/* Whether the shard uses the HPA through its own hpa. */
static bool
pa_shard_uses_own_hpa(pa_shard_t *shard) {
	return pa_shard_uses_hpa(shard) && shard->hpa != NULL;
}

void
pa_shard_destroy(tsdn_t *tsdn, pa_shard_t *shard) {
	pac_destroy(tsdn, &shard->pac);
	if (shard->hpa != NULL) {
		hpa_shard_destroy(tsdn, shard->hpa);
	}
}

/* Records that component reported deferred work, if it did. */
static void
pa_deferred_work_add(pa_deferred_work_t *deferred_work_generated,
    pa_deferred_work_t component, bool generated) {
	if (generated) {
		*deferred_work_generated |= component;
	}
}

/* The component an extent belongs to, for pa_deferred_work_add(). */
static pa_deferred_work_t
pa_deferred_work_component(const edata_t *edata) {
	return edata_pai_get(edata) == EXTENT_PAI_HPA ? PA_DEFERRED_WORK_HPA
	                                              : PA_DEFERRED_WORK_PAC;
}

edata_t *
pa_alloc(tsdn_t *tsdn, pa_shard_t *shard, size_t size, size_t usize,
    size_t alignment, bool slab, bool zero, bool guarded,
    pa_deferred_work_t *deferred_work_generated) {
	witness_assert_depth_to_rank(
	    tsdn_witness_tsdp_get(tsdn), WITNESS_RANK_CORE, 0);
	/* Suppress spurious warning from static analysis */
	assert(shard != NULL);
	assert(!guarded || alignment <= PAGE);
	assert(usize > 0 && usize <= size);

	edata_t     *edata = NULL;
	hpa_shard_t *hpa = NULL;
	if (!guarded && pa_shard_uses_hpa(shard)) {
		/*
		 * On the global HPA shard sets, usize picks the set and the
		 * shard's index picks the set's shard; NULL if no set serves
		 * usize.
		 */
		if (pa_shard_on_hpa_sets(shard)) {
			hpa = hpa_route(
			    tsdn, &hpa_shard_sets_global, usize, shard->ind);
		} else {
			hpa = shard->hpa;
		}
		if (hpa != NULL) {
			bool generated = false;
			edata = hpa_alloc(tsdn, hpa, size, alignment, zero,
			    /* guarded */ false, slab, &generated);
			pa_deferred_work_add(deferred_work_generated,
			    PA_DEFERRED_WORK_HPA, generated);
		}
	}
	/*
	 * Fall back to the PAC if the HPA is off or couldn't serve the given
	 * allocation request.
	 */
	if (edata == NULL) {
		bool generated = false;
		edata = pac_alloc(tsdn, &shard->pac, size, alignment, zero,
		    guarded, slab, &generated);
		pa_deferred_work_add(
		    deferred_work_generated, PA_DEFERRED_WORK_PAC, generated);
	}
	if (edata != NULL) {
		assert(edata_size_get(edata) == size);
		/* HPA extents get the requesting arena before publication. */
		if (edata_pai_get(edata) == EXTENT_PAI_HPA) {
			assert(edata_arena_ind_get_maybe_unassociated(edata)
			    == EDATA_ARENA_IND_UNASSOCIATED);
			edata_arena_ind_set(edata, shard->ind);
			assert(hpdata_shard_get(edata_ps_get(edata)) == hpa);
		}
		assert(edata_arena_ind_get(edata) == shard->ind);
		pa_nactive_add(shard, size >> LG_PAGE);
		szind_t szind = sz_size2index(usize);
		emap_remap(tsdn, shard->emap, edata, szind, slab);
		edata_szind_set(edata, szind);
		edata_slab_set(edata, slab);
		if (slab && (size > 2 * PAGE)) {
			emap_register_interior(tsdn, shard->emap, edata, szind);
		}
	}
	return edata;
}

bool
pa_expand(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata, size_t old_size,
    size_t new_size, szind_t szind, bool zero,
    pa_deferred_work_t *deferred_work_generated) {
	assert(new_size > old_size);
	assert(edata_size_get(edata) == old_size);
	assert((new_size & PAGE_MASK) == 0);
	if (edata_guarded_get(edata)) {
		return true;
	}
	size_t expand_amount = new_size - old_size;

	bool error;
	bool generated = false;
	if (edata_pai_get(edata) == EXTENT_PAI_HPA) {
		/*
		 * No new HPA pages once the HPA is disabled.  The extent's
		 * pageslab records its HPA shard, as in pa_dalloc().
		 */
		error = !pa_shard_uses_hpa(shard)
		    || hpa_expand(tsdn, hpdata_shard_get(edata_ps_get(edata)),
		        edata, old_size, new_size, zero, &generated);
	} else {
		error = pac_expand(tsdn, &shard->pac, edata, old_size, new_size,
		    zero, &generated);
	}
	if (error) {
		return true;
	}
	pa_deferred_work_add(deferred_work_generated,
	    pa_deferred_work_component(edata), generated);

	pa_nactive_add(shard, expand_amount >> LG_PAGE);
	edata_szind_set(edata, szind);
	emap_remap(tsdn, shard->emap, edata, szind, /* slab */ false);
	return false;
}

bool
pa_shrink(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata, size_t old_size,
    size_t new_size, szind_t szind,
    pa_deferred_work_t *deferred_work_generated) {
	assert(new_size < old_size);
	assert(edata_size_get(edata) == old_size);
	assert((new_size & PAGE_MASK) == 0);
	if (edata_guarded_get(edata)) {
		return true;
	}
	size_t shrink_amount = old_size - new_size;

	bool generated = false;
	if (edata_pai_get(edata) == EXTENT_PAI_HPA) {
		hpa_shrink(tsdn, hpdata_shard_get(edata_ps_get(edata)), edata,
		    old_size, new_size, &generated);
	} else if (pac_shrink(tsdn, &shard->pac, edata, old_size, new_size,
	               &generated)) {
		return true;
	}
	pa_deferred_work_add(deferred_work_generated,
	    pa_deferred_work_component(edata), generated);
	pa_nactive_sub(shard, shrink_amount >> LG_PAGE);

	edata_szind_set(edata, szind);
	emap_remap(tsdn, shard->emap, edata, szind, /* slab */ false);
	return false;
}

void
pa_dalloc(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata,
    pa_deferred_work_t *deferred_work_generated) {
	emap_remap(tsdn, shard->emap, edata, SC_NSIZES, /* slab */ false);
	if (edata_slab_get(edata)) {
		emap_deregister_interior(tsdn, shard->emap, edata);
		/*
		 * The slab state of the extent isn't cleared.  It may be used
		 * by the pai implementation, e.g. to make caching decisions.
		 */
	}
	edata_addr_set(edata, edata_base_get(edata));
	edata_szind_set(edata, SC_NSIZES);
	pa_nactive_sub(shard, edata_size_get(edata) >> LG_PAGE);
	/* Before the free, which may reuse edata. */
	pa_deferred_work_t component = pa_deferred_work_component(edata);
	bool               generated = false;
	if (edata_pai_get(edata) == EXTENT_PAI_HPA) {
		/* An extent cached by the HPA or SEC has no arena owner. */
		edata_arena_ind_set(edata, EDATA_ARENA_IND_UNASSOCIATED);
		/* Back to the HPA shard it came from. */
		hpa_dalloc(tsdn, hpdata_shard_get(edata_ps_get(edata)), edata,
		    &generated);
	} else {
		pac_dalloc(tsdn, &shard->pac, edata, &generated);
	}
	pa_deferred_work_add(deferred_work_generated, component, generated);
}

bool
pa_decay_ms_set(tsdn_t *tsdn, pa_shard_t *shard, extent_state_t state,
    ssize_t decay_ms) {
	return pac_decay_ms_set(tsdn, &shard->pac, state, decay_ms);
}

ssize_t
pa_decay_ms_get(pa_shard_t *shard, extent_state_t state) {
	return pac_decay_ms_get(&shard->pac, state);
}

void
pa_shard_set_deferral_allowed(
    tsdn_t *tsdn, pa_shard_t *shard, bool deferral_allowed) {
	if (pa_shard_uses_own_hpa(shard)) {
		hpa_shard_set_deferral_allowed(
		    tsdn, shard->hpa, deferral_allowed);
	}
}

/*
 * Background thread 0, which drives the shard sets' deferred work, if it
 * sleeps with no deadline: like pac_wake_bg_on_deferred() for the arena's.
 */
void
pa_wake_bg_on_hpa_sets_deferred(tsdn_t *tsdn) {
	if (!background_thread_enabled()) {
		return;
	}
	background_thread_info_t *info = background_thread_info_get(0);
	if (!background_thread_indefinite_sleep(info)
	    || malloc_mutex_trylock(tsdn, &info->mtx)) {
		return;
	}
	if (background_thread_is_started(info)
	    && background_thread_indefinite_sleep(info)) {
		background_thread_wakeup_early(info, NULL);
	}
	malloc_mutex_unlock(tsdn, &info->mtx);
}

void
pa_shard_handle_deferred_work(tsdn_t *tsdn, pa_shard_t *shard,
    pa_deferred_work_t deferred_work_generated) {
	witness_assert_depth_to_rank(
	    tsdn_witness_tsdp_get(tsdn), WITNESS_RANK_CORE, 0);

	bool pac = (deferred_work_generated & PA_DEFERRED_WORK_PAC) != 0;
	bool hpa = (deferred_work_generated & PA_DEFERRED_WORK_HPA) != 0;
	if (pac && pac_decay_immediately(&shard->pac)) {
		pac_decay_all_now(tsdn, &shard->pac, extent_state_dirty);
	}
	if (!background_thread_enabled()) {
		return;
	}
	/*
	 * The arena's thread drives its PAC and its own HPA shard; thread 0
	 * drives the HPA shard sets, which serve all the HPA work of a shard on
	 * them.
	 */
	bool hpa_sets = hpa && pa_shard_on_hpa_sets(shard);
	if (pac || (hpa && !hpa_sets)) {
		pac_wake_bg_on_deferred(tsdn, &shard->pac);
	}
	if (hpa_sets) {
		pa_wake_bg_on_hpa_sets_deferred(tsdn);
	}
}

void
pa_shard_do_deferred_work(
    tsdn_t *tsdn, pa_shard_t *shard, bool is_background_thread) {
	pac_do_deferred_work(tsdn, &shard->pac, is_background_thread);
	/*
	 * Application threads self-throttle HPA deferred work inline from their
	 * own alloc/dalloc path (hpa_shard_maybe_do_deferred_work, capped), so
	 * only drive it (forced, uncapped) from here on the background thread.
	 */
	if (is_background_thread && pa_shard_uses_own_hpa(shard)) {
		hpa_shard_do_deferred_work(tsdn, shard->hpa);
	}
}

/*
 * Get time until next deferred work ought to happen. If there are multiple
 * things that have been deferred, this function calculates the time until
 * the soonest of those things.
 */
uint64_t
pa_shard_time_until_deferred_work(tsdn_t *tsdn, pa_shard_t *shard) {
	uint64_t time = pac_time_until_deferred_work(tsdn, &shard->pac);
	if (time == DEFERRED_WORK_MIN) {
		return time;
	}

	if (pa_shard_uses_own_hpa(shard)) {
		uint64_t hpa = hpa_time_until_deferred_work(
		    tsdn, shard->hpa);
		if (hpa < time) {
			time = hpa;
		}
	}
	return time;
}
