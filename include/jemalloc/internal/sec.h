#ifndef JEMALLOC_INTERNAL_SEC_H
#define JEMALLOC_INTERNAL_SEC_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/base.h"
#include "jemalloc/internal/atomic.h"
#include "jemalloc/internal/edata.h"
#include "jemalloc/internal/mutex.h"
#include "jemalloc/internal/sec_opts.h"
#include "jemalloc/internal/tsd_types.h"

/*
 * Small extent cache.
 *
 * This includes some utilities to cache small extents.  We have a per-pszind
 * bin with its own list of extents of that size.  We don't try to do any
 * coalescing of extents (since it would in general require cross-shard locks or
 * knowledge of the underlying PAI implementation).
 */

typedef struct sec_bin_stats_s sec_bin_stats_t;
struct sec_bin_stats_s {
	/* Number of alloc requests that did not find extent in this bin */
	size_t nmisses;
	/* Number of successful alloc requests. */
	size_t nhits;
	/* Number of dallocs causing the flush */
	size_t ndalloc_flush;
	/* Number of dallocs not causing the flush */
	size_t ndalloc_noflush;
	/* Number of fills that hit max_bytes */
	size_t noverfills;
};
typedef struct sec_stats_s sec_stats_t;
struct sec_stats_s {
	/* Sum of bytes_cur across all shards. */
	size_t bytes;
	/* Subset of bytes that are pinned. */
	size_t bytes_pinned;

	/* Totals of bin_stats. */
	sec_bin_stats_t total;
};

typedef struct sec_pszind_stats_s sec_pszind_stats_t;
struct sec_pszind_stats_s {
	size_t nextents;
	size_t bytes;
	size_t nextents_pinned;
	size_t bytes_pinned;
};

static inline void
sec_bin_stats_accum(sec_bin_stats_t *dst, sec_bin_stats_t *src) {
	dst->nmisses += src->nmisses;
	dst->nhits += src->nhits;
	dst->ndalloc_flush += src->ndalloc_flush;
	dst->ndalloc_noflush += src->ndalloc_noflush;
	dst->noverfills += src->noverfills;
}

static inline void
sec_stats_accum(sec_stats_t *dst, sec_stats_t *src) {
	dst->bytes += src->bytes;
	dst->bytes_pinned += src->bytes_pinned;
	sec_bin_stats_accum(&dst->total, &src->total);
}

/* A collections of free extents, all of the same size. */
typedef struct sec_bin_s sec_bin_t;
struct sec_bin_s {
	/*
	 * Protects the freelist and synchronizes counter updates.
	 */
	malloc_mutex_t mtx;

	/*
	 * Number of bytes in this particular bin.
	 */
	atomic_zu_t         bytes_cur;
	atomic_zu_t         bytes_pinned_cur;
	edata_list_active_t freelist;
	atomic_zu_t         nmisses;
	atomic_zu_t         nhits;
	atomic_zu_t         ndalloc_flush;
	atomic_zu_t         ndalloc_noflush;
	atomic_zu_t         noverfills;
	/* Saturating hit reference count [0..7] for shared clock eviction. */
	atomic_u32_t clock_ref;
	/*
	 * Per-bin batched deltas flushed to sec_class_t / sec_t periodically
	 * under bin->mtx so hot-path ops never bounce shared cachelines.
	 */
	ssize_t  bytes_delta;
	uint16_t ops_batch;
	uint16_t misses_batch;
	uint16_t evicts_batch;
	uint16_t lock_ops_batch;
	uint16_t lock_cont_batch;
	/* Total bin ops observed at the last sec_trim() pass (relaxed). */
	atomic_zu_t last_trim_ops;
};

/*
 * Per-size-class sharding descriptor: each size class starts at 1 active shard
 * (zero dispersion of uncontended sizes) and grows +1 up to sec->opts.nshards
 * independently when its own bins see sustained lock contention.
 */
typedef struct sec_class_s sec_class_t;
struct sec_class_s {
	atomic_u_t   active_nshards;
	atomic_zu_t  lock_ops;
	atomic_zu_t  lock_contended;
	/* Windowed lock stats read and reset by sec_trim() for shard shrink. */
	atomic_zu_t  trim_lock_ops;
	atomic_zu_t  trim_lock_contended;
	unsigned     low_cont_streak;
	sec_bin_t   *bins;
};

typedef struct sec_s sec_t;
struct sec_s {
	sec_opts_t   opts;
	sec_bin_t   *bins;
	sec_class_t *classes;
	pszind_t     npsizes;
	/*
	 * Shared self-sizing byte budget across all active bins, with a
	 * diminishing-returns guard (only keeps a doubling if miss rate drops
	 * meaningfully).  Read-mostly budget_cur sits apart from counters.
	 */
	atomic_zu_t  budget_cur;
	/* Optional external ceiling (e.g. from HPA allowed_dirty); 0 = none. */
	atomic_zu_t  budget_cap;
	JEMALLOC_ALIGNED(CACHELINE) atomic_zu_t bytes_total;
	atomic_b_t   evicting;
	uint32_t     clock_hand;
	atomic_zu_t  epoch_ops;
	atomic_zu_t  epoch_misses;
	atomic_zu_t  epoch_evicts;
};

static inline bool
sec_is_used(const sec_t *sec) {
	return sec->opts.nshards != 0;
}

static inline bool
sec_size_supported(const sec_t *sec, size_t size) {
	return size <= sec->opts.max_alloc;
}

/* Min number of extents we will allocate when expanding the SEC. */
#define SEC_MIN_NALLOCS 2

/* Max number of extents we will allocate out of a single huge page. */
#define SEC_MAX_NALLOCS 8

/* Attempt to fill the SEC up to max_bytes / SEC_MAX_BYTES_DIV */
#define SEC_MAX_BYTES_DIV 4

/*
 * Calculate the min and max number of extents we will try to allocate
 * when expanding the SEC. We will attempt to allocate at least min
 * extents and up to max extents depending on whether we can allocate
 * them out of a huge page we have already allocated out of. Both
 * min and max should the in the range [1, SEC_MAX_NALLOCS].
 */
void sec_calc_nallocs_for_size(
    sec_t *sec, size_t size, size_t *min_nallocs, size_t *max_nallocs);

/*
 * Lazily picks (and caches in *idxp) a shard for the calling thread.  Different
 * SEC instances pass independent per-thread uint8_t slots, initialized to
 * (uint8_t)-1.
 */
uint8_t sec_shard_pick(tsd_t *tsd, sec_t *sec, uint8_t *idxp);

/* Callers must ensure sec_size_supported(sec, size). */
edata_t *sec_alloc(tsdn_t *tsdn, sec_t *sec, size_t size, uint8_t shard);
void     sec_fill(tsdn_t *tsdn, sec_t *sec, size_t size,
        edata_list_active_t *result, size_t nallocs, uint8_t shard);

/*
 * Callers must ensure sec_size_supported(sec, edata_size).
 *
 * Upon return dalloc_list may be empty if edata is consumed by sec or non-empty
 * if there are extents that need to be flushed from cache.  Please note, that
 * if we need to flush, extent(s) returned in the list to be deallocated
 * will almost certainly not contain the one being dalloc-ed (that one will be
 * considered "hot" and preserved in the cache, while "colder" ones are
 * returned).
 */
void sec_dalloc(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *dalloc_list,
    uint8_t shard);

bool sec_init(tsdn_t *tsdn, sec_t *sec, base_t *base, const sec_opts_t *opts);

/* Fills to_flush with extents that need to be deallocated */
void sec_flush(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *to_flush);

/* Detach unused inventory from bins whose locks are available. */
static inline void
sec_budget_cap_set(sec_t *sec, size_t cap) {
	atomic_store_zu(&sec->budget_cap, cap, ATOMIC_RELAXED);
}

void sec_trim(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *to_flush);

/*
 * Morally, these two stats methods probably ought to be a single one (and the
 * mutex_prof_data ought to live in the sec_stats_t.  But splitting them apart
 * lets them fit easily into the pa_shard stats framework (which also has this
 * split), which simplifies the stats management.
 */
void sec_stats_merge(tsdn_t *tsdn, const sec_t *sec, sec_stats_t *stats);
void sec_stats_merge_pszind(
    tsdn_t *tsdn, const sec_t *sec, pszind_t pszind,
    sec_pszind_stats_t *stats);
void sec_mutex_stats_read(
    tsdn_t *tsdn, sec_t *sec, mutex_prof_data_t *mutex_prof_data);
/* Resets the mutex statistics of every bin. */
void sec_mutex_stats_reset(tsdn_t *tsdn, sec_t *sec);

/*
 * We use the arena lock ordering; these are acquired in phase 2 of forking, but
 * should be acquired before the underlying allocator mutexes.
 */
void sec_prefork2(tsdn_t *tsdn, sec_t *sec);
void sec_postfork_parent(tsdn_t *tsdn, sec_t *sec);
void sec_postfork_child(tsdn_t *tsdn, sec_t *sec);

#endif /* JEMALLOC_INTERNAL_SEC_H */
