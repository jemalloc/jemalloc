#ifndef JEMALLOC_INTERNAL_HPA_CENTRAL_H
#define JEMALLOC_INTERNAL_HPA_CENTRAL_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/atomic.h"
#include "jemalloc/internal/base.h"
#include "jemalloc/internal/hpa_hooks.h"
#include "jemalloc/internal/hpdata.h"
#include "jemalloc/internal/mutex.h"
#include "jemalloc/internal/tsd_types.h"

typedef struct hpa_central_s hpa_central_t;
struct hpa_central_s {
	/*
	 * Guards expansion of eden.  We separate this from the regular mutex so
	 * that cheaper operations can still continue while we're doing the OS
	 * call.
	 */
	malloc_mutex_t grow_mtx;
	/*
	 * Either NULL (if empty), or some integer multiple of a
	 * hugepage-aligned number of hugepages.  We carve them off one at a
	 * time to satisfy new pageslab requests.
	 *
	 * Guarded by grow_mtx; eden_len is atomic so stats can read it unlocked.
	 */
	void       *eden;
	atomic_zu_t eden_len;
	/* Source for metadata. */
	base_t *base;

	/*
	 * Monotonic pageslab age shared across all HPA shards backed by this
	 * central.
	 */
	atomic_zu_t age_counter;

	/* The HPA hooks. */
	hpa_hooks_t hooks;
};

static inline uint64_t
hpa_central_age_next(hpa_central_t *central) {
	return (uint64_t)atomic_fetch_add_zu(
	    &central->age_counter, 1, ATOMIC_RELAXED);
}

bool hpa_central_init(
    hpa_central_t *central, base_t *base, const hpa_hooks_t *hooks);

size_t    hpa_central_eden_len_get(hpa_central_t *central);
hpdata_t *hpa_central_extract(tsdn_t *tsdn, hpa_central_t *central, size_t size,
    uint64_t age, bool hugify_eager, bool *oom);

#endif /* JEMALLOC_INTERNAL_HPA_CENTRAL_H */
