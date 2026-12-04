#ifndef JEMALLOC_INTERNAL_PA_H
#define JEMALLOC_INTERNAL_PA_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/base.h"
#include "jemalloc/internal/decay.h"
#include "jemalloc/internal/ecache.h"
#include "jemalloc/internal/edata_cache.h"
#include "jemalloc/internal/emap.h"
#include "jemalloc/internal/hpa.h"
#include "jemalloc/internal/lockedint.h"
#include "jemalloc/internal/pac.h"
#include "jemalloc/internal/sec.h"

/*
 * The page allocator; responsible for acquiring pages of memory for
 * allocations.  It dispatches each page-level allocation request to either
 * the PAC ("page allocator classic") or the HPA ("hugepage allocator")
 * by calling their pac_*() / hpa_*() entry points directly.
 */

typedef struct pa_central_s pa_central_t;
struct pa_central_s {
	hpa_central_t hpa;
};

/*
 * The stats for a particular pa_shard.  Because of the way the ctl module
 * handles stats epoch data collection (it has its own arena_stats, and merges
 * the stats from each arena into it), this needs to live in the arena_stats_t;
 * hence we define it here and let the pa_shard have a pointer (rather than the
 * more natural approach of just embedding it in the pa_shard itself).
 *
 * We follow the arena_stats_t approach of marking the derived fields.  These
 * are the ones that are not maintained on their own; instead, their values are
 * derived during those stats merges.
 */
typedef struct pa_shard_stats_s pa_shard_stats_t;
struct pa_shard_stats_s {
	/* Number of edata_t structs allocated by base, but not being used. */
	size_t edata_avail; /* Derived. */
	/*
	 * Stats specific to the PAC.  For now, these are the only stats that
	 * exist, but there will eventually be other page allocators.  Things
	 * like edata_avail make sense in a cross-PA sense, but things like
	 * npurges don't.
	 */
	pac_stats_t pac_stats;
};

/*
 * The local allocator handle.  Keeps the state necessary to satisfy page-sized
 * allocations.
 *
 * The contents are mostly internal to the PA module.  The key exception is that
 * arena decay code is allowed to grab pointers to the dirty and muzzy ecaches
 * decay_ts, for a couple of queries, passing them back to a PA function, or
 * acquiring decay.mtx and looking at decay.purging.  The reasoning is that,
 * while PA decides what and how to purge, the arena code decides when and where
 * (e.g. on what thread).  It's allowed to use the presence of another purger to
 * decide.
 * (The background thread code also touches some other decay internals, but
 * that's not fundamental; its' just an artifact of a partial refactoring, and
 * its accesses could be straightforwardly moved inside the decay module).
 */
typedef struct pa_shard_s pa_shard_t;
struct pa_shard_s {
	/* The central PA this shard is associated with. */
	pa_central_t *central;

	/*
	 * Number of pages in active extents.
	 *
	 * Synchronization: atomic.
	 */
	atomic_zu_t nactive;

	/*
	 * Whether or not we use the HPA allocator, either the global HPA
	 * shard sets or hpa, the shard's own HPA shard
	 * (pa_shard_on_hpa_sets() tells which).  Atomic since it may be
	 * concurrently modified by a thread setting extent hooks.  Note that we
	 * may still do HPA operations even when use_hpa is changed from true
	 * to false, we'll free back to the HPA allocator for allocations
	 * allocated from them.
	 */
	atomic_b_t use_hpa;

	/*
	 * Whether the shard's own HPA shard was ever used; it stays false
	 * for a shard on the global HPA shard sets.  If we never used it to
	 * begin with, it wasn't initialized, and so we shouldn't try to
	 * acquire its mutexes during fork.
	 */
	bool ever_used_hpa;

	hpa_shard_t hpa;

	/* The source of edata_t objects. */
	edata_cache_t edata_cache;

	unsigned ind;

	malloc_mutex_t   *stats_mtx;
	pa_shard_stats_t *stats;

	/* The emap this shard is tied to. */
	emap_t *emap;

	/* The base from which we get the ehooks and allocate metadat. */
	base_t *base;

	/* Allocates from a PAC. */
	pac_t pac;
};

static inline ehooks_t *
pa_shard_ehooks_get(const pa_shard_t *shard) {
	return base_ehooks_get(shard->base);
}

/* Returns true on error. */
bool pa_central_init(pa_central_t *central, base_t *base, bool hpa,
    const hpa_hooks_t *hpa_hooks);

/* Returns true on error. */
bool pa_shard_init(tsdn_t *tsdn, pa_shard_t *shard, pa_central_t *central,
    emap_t *emap, base_t *base, unsigned ind, pa_shard_stats_t *stats,
    malloc_mutex_t *stats_mtx, nstime_t *cur_time, size_t oversize_threshold,
    ssize_t dirty_decay_ms, ssize_t muzzy_decay_ms);

/*
 * This isn't exposed to users; we allow late enablement of the HPA shard so
 * that we can boot without worrying about the HPA, then turn it on in a0.
 */
bool pa_shard_enable_hpa(tsdn_t *tsdn, pa_shard_t *shard,
    const hpa_shard_opts_t *hpa_opts, const sec_opts_t *hpa_sec_opts);

/*
 * Whether the shard's HPA is the global HPA shard sets rather than its own
 * hpa: true for an automatic arena's shard once the sets are booted.
 * Whether the shard uses the HPA at all is use_hpa.
 */
bool pa_shard_on_hpa_sets(pa_shard_t *shard);

/*
 * Like pa_shard_enable_hpa(), but for a shard on the global HPA shard sets,
 * which allocates from them instead of from a shard of its own.
 */
void pa_shard_enable_hpa_sets(pa_shard_t *shard);

/*
 * We stop using the HPA when custom extent hooks are installed, but still
 * redirect deallocations to it.
 */
void pa_shard_disable_hpa(tsdn_t *tsdn, pa_shard_t *shard);

/*
 * This does the PA-specific parts of arena reset (i.e. freeing all active
 * allocations).
 */
void pa_shard_reset(tsdn_t *tsdn, pa_shard_t *shard);

/*
 * Destroy all the remaining retained extents.  Should only be called after
 * decaying all active, dirty, and muzzy extents to the retained state, as the
 * last step in destroying the shard.
 */
void pa_shard_destroy(tsdn_t *tsdn, pa_shard_t *shard);

/*
 * The components a pa operation left deferred work in, for
 * pa_shard_handle_deferred_work() to notify only the background threads that
 * drive them.  HPA is the HPA shard the operation used: the shard's own, or
 * one of the global HPA shard sets.  pa_alloc(), pa_expand(), pa_shrink() and
 * pa_dalloc() add their components to the caller's mask, which starts at 0.
 */
typedef unsigned pa_deferred_work_t;
#define PA_DEFERRED_WORK_PAC ((pa_deferred_work_t)1 << 0)
#define PA_DEFERRED_WORK_HPA ((pa_deferred_work_t)1 << 1)

/*
 * Flush the shard's front caches (SEC + HPA) back to the ecaches.  If all is
 * true, also fully decay-purge the PAC dirty (and muzzy, unless skipped) extents
 * to the OS -- the "save as much memory as possible" path.  Returns
 * PA_DEFERRED_WORK_HPA if the HPA is left with deferred work, e.g. purging the
 * flushed pages.  PAC work is not reported: with all, the flush purges the PAC
 * itself, unless another thread is purging it; without, the extents flushed
 * from the PAC's SEC wait for decay.
 */
pa_deferred_work_t pa_shard_flush(tsdn_t *tsdn, pa_shard_t *shard, bool all);

/*
 * Gets an edata for the given allocation.  size is the extent size; usize is
 * the usable size of the allocation it backs.
 */
edata_t *pa_alloc(tsdn_t *tsdn, pa_shard_t *shard, size_t size, size_t usize,
    size_t alignment, bool slab, bool zero, bool guarded,
    pa_deferred_work_t *deferred_work_generated);
/* Returns true on error, in which case nothing changed. */
bool pa_expand(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata, size_t old_size,
    size_t new_size, szind_t szind, bool zero,
    pa_deferred_work_t *deferred_work_generated);
/*
 * The same.  Adds to *deferred_work_generated the components left with
 * deferred work, e.g. new dirty pages.
 */
bool pa_shrink(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata, size_t old_size,
    size_t new_size, szind_t szind,
    pa_deferred_work_t *deferred_work_generated);
/*
 * Frees the given edata back to the pa.  Adds to *deferred_work_generated
 * like pa_shrink().
 * (We could make it the return value of course, but this is more consistent
 * with the shrink pathway and our error codes here).
 */
void    pa_dalloc(tsdn_t *tsdn, pa_shard_t *shard, edata_t *edata,
       pa_deferred_work_t *deferred_work_generated);
bool    pa_decay_ms_set(tsdn_t *tsdn, pa_shard_t *shard, extent_state_t state,
       ssize_t decay_ms);
ssize_t pa_decay_ms_get(pa_shard_t *shard, extent_state_t state);

void pa_shard_set_deferral_allowed(
    tsdn_t *tsdn, pa_shard_t *shard, bool deferral_allowed);
/*
 * Do deferred work on this PA shard: dispatch to PAC (decay-purge) then HPA,
 * if the shard has an HPA shard of its own in use.  HPA shard sets deferred
 * work is handled elsewhere.  Each allocator owns its own policy -- PAC
 * decides eagerness from is_background_thread and, on the application path,
 * notifies the background thread; the bg-thread driver passes
 * is_background_thread=true and is never self-notified.
 */
void     pa_shard_do_deferred_work(
    tsdn_t *tsdn, pa_shard_t *shard, bool is_background_thread);
void     pa_shard_try_deferred_work(tsdn_t *tsdn, pa_shard_t *shard);
uint64_t pa_shard_time_until_deferred_work(tsdn_t *tsdn, pa_shard_t *shard);

/*
 * Called on the application path after a pa operation (alloc/expand/shrink/
 * dalloc/flush) reports deferred_work_generated -- i.e. it left PAC decay due
 * or HPA work (hugify/dehugify/purge) pending.  For PAC work, if PAC dirty
 * decay is immediate (dirty_decay_ms == 0), purge dirty synchronously.  Then,
 * if background threads are enabled, wake each idle (sleeping indefinitely)
 * thread that drives a component with work, so it runs promptly rather than
 * at the next scheduled wakeup: the arena's thread for its PAC and its own
 * HPA shard, thread 0 for the HPA shard sets.
 *
 * Application thread only; must never be called on the background thread.
 */
void pa_shard_handle_deferred_work(tsdn_t *tsdn, pa_shard_t *shard,
    pa_deferred_work_t deferred_work_generated);

/* Wake background thread 0, which drives the HPA shard sets, if idle. */
void pa_wake_bg_on_hpa_sets_deferred(tsdn_t *tsdn);

/******************************************************************************/
/*
 * Various bits of "boring" functionality that are still part of this module,
 * but that we relegate to pa_extra.c, to keep the core logic in pa.c as
 * readable as possible.
 */

/*
 * These fork phases are synchronized with the arena fork phase numbering to
 * make it easy to keep straight. That's why there's no prefork1.
 */
void pa_shard_prefork0(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_prefork2(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_prefork3(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_prefork4(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_prefork5(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_postfork_parent(tsdn_t *tsdn, pa_shard_t *shard);
void pa_shard_postfork_child(tsdn_t *tsdn, pa_shard_t *shard);

size_t pa_shard_nactive(const pa_shard_t *shard);

void pa_shard_basic_stats_merge(
    const pa_shard_t *shard, size_t *nactive, size_t *ndirty, size_t *nmuzzy);

void pa_shard_stats_merge(tsdn_t *tsdn, pa_shard_t *shard,
    pa_shard_stats_t *pa_shard_stats_out, pac_estats_t *estats_out,
    hpa_shard_stats_t *hpa_stats_out, size_t *resident);

/*
 * Reads the PA-owned mutex stats into the output stats array, at the
 * appropriate positions.  Morally, these stats should really live in
 * pa_shard_stats_t, but the indices are sort of baked into the various mutex
 * prof macros.  This would be a good thing to do at some point.
 */
void pa_shard_mtx_stats_read(tsdn_t *tsdn, pa_shard_t *shard,
    mutex_prof_data_t mutex_prof_data[mutex_prof_num_arena_mutexes]);

#endif /* JEMALLOC_INTERNAL_PA_H */
