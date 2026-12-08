#include "jemalloc/internal/jemalloc_preamble.h"

#include "jemalloc/internal/sec.h"
#include "jemalloc/internal/witness.h"

static bool
sec_bin_init(sec_bin_t *bin) {
	atomic_store_zu(&bin->bytes_cur, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->bytes_pinned_cur, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->ndalloc_flush, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->nmisses, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->nhits, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->ndalloc_noflush, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->noverfills, 0, ATOMIC_RELAXED);
	atomic_store_u32(&bin->clock_ref, 0U, ATOMIC_RELAXED);
	bin->bytes_delta = 0;
	bin->ops_batch = 0;
	bin->misses_batch = 0;
	bin->evicts_batch = 0;
	bin->lock_ops_batch = 0;
	bin->lock_cont_batch = 0;
	atomic_store_zu(&bin->last_trim_ops, 0, ATOMIC_RELAXED);
	edata_list_active_init(&bin->freelist);
	bool err = malloc_mutex_init(&bin->mtx, "sec_bin", WITNESS_RANK_SEC_BIN,
	    malloc_mutex_rank_exclusive);
	if (err) {
		return true;
	}

	return false;
}

bool
sec_init(tsdn_t *tsdn, sec_t *sec, base_t *base, const sec_opts_t *opts) {
	/*
	 * Invariant: max_alloc == 0 whenever nshards == 0.  This lets
	 * sec_size_supported() collapse to a single comparison.
	 */
	sec->opts = *opts;
	sec->bins = NULL;
	sec->classes = NULL;
	sec->npsizes = 0;
	if (opts->nshards == 0) {
		sec->opts.max_alloc = 0;
		return false;
	}
	assert(opts->nshards <= 255);
	assert(opts->max_alloc >= PAGE);

	/*
	 * Same as tcache, sec do not cache allocs/dallocs larger than
	 * USIZE_GROW_SLOW_THRESHOLD because the usize above this increases
	 * by PAGE and the number of usizes is too large.
	 */
	assert(opts->max_alloc <= USIZE_GROW_SLOW_THRESHOLD);

	size_t   max_alloc = PAGE_FLOOR(opts->max_alloc);
	pszind_t npsizes = sz_psz2ind(max_alloc) + 1;

	size_t ntotal_bins = opts->nshards * (size_t)npsizes;
	size_t sz_bins = sizeof(sec_bin_t) * ntotal_bins;
	size_t sz_classes = sizeof(sec_class_t) * (size_t)npsizes;
	void  *dynalloc = base_alloc(tsdn, base, sz_bins, CACHELINE);
	void  *clsalloc = base_alloc(tsdn, base, sz_classes, CACHELINE);
	if (dynalloc == NULL || clsalloc == NULL) {
		sec->opts.nshards = 0;
		sec->opts.max_alloc = 0;
		return true;
	}
	sec->bins = (sec_bin_t *)dynalloc;
	sec->classes = (sec_class_t *)clsalloc;
	for (size_t j = 0; j < ntotal_bins; j++) {
		if (sec_bin_init(&sec->bins[j])) {
			sec->opts.nshards = 0;
			sec->opts.max_alloc = 0;
			return true;
		}
	}
	for (pszind_t p = 0; p < npsizes; p++) {
		sec_class_t *cls = &sec->classes[p];
		atomic_store_u(&cls->active_nshards, 1U, ATOMIC_RELAXED);
		atomic_store_zu(&cls->lock_ops, 0, ATOMIC_RELAXED);
		atomic_store_zu(&cls->lock_contended, 0, ATOMIC_RELAXED);
		atomic_store_zu(&cls->trim_lock_ops, 0, ATOMIC_RELAXED);
		atomic_store_zu(&cls->trim_lock_contended, 0, ATOMIC_RELAXED);
		cls->low_cont_streak = 0;
		cls->bins = &sec->bins[(size_t)p * opts->nshards];
	}
	sec->npsizes = npsizes;
	atomic_store_zu(&sec->bytes_total, 0, ATOMIC_RELAXED);
	atomic_store_b(&sec->evicting, false, ATOMIC_RELAXED);
	sec->clock_hand = 0U;
	atomic_store_zu(&sec->budget_cur, 0, ATOMIC_RELAXED);
	atomic_store_zu(&sec->budget_cap, 0, ATOMIC_RELAXED);
	atomic_store_zu(&sec->epoch_ops, 0, ATOMIC_RELAXED);
	atomic_store_zu(&sec->epoch_misses, 0, ATOMIC_RELAXED);
	atomic_store_zu(&sec->epoch_evicts, 0, ATOMIC_RELAXED);

	return false;
}

uint8_t
sec_shard_pick(tsd_t *tsd, sec_t *sec, uint8_t *idxp) {
	/*
	 * Eventually, we should implement affinity, tracking source shard using
	 * the edata_t's newly freed up fields.  For now, just randomly
	 * distribute across all shards.
	 *
	 * Callers must ensure sec->opts.nshards > 1.
	 */
	assert(sec->opts.nshards > 1);
	if (*idxp == (uint8_t)-1) {
		/*
		 * First use; initialize using the trick from Daniel Lemire's
		 * "A fast alternative to the modulo reduction.  Use a 64 bit
		 * number to store 32 bits, since we'll deliberately overflow
		 * when we multiply by the number of shards.
		 */
		uint64_t rand32 = prng_lg_range_u64(
		    tsd_prng_statep_get(tsd), 32);
		uint32_t idx = (uint32_t)((rand32 * (uint64_t)sec->opts.nshards)
		    >> 32);
		assert(idx < (uint32_t)sec->opts.nshards);
		*idxp = (uint8_t)idx;
	}
	return *idxp;
}

void
sec_calc_nallocs_for_size(
    sec_t *sec, size_t size, size_t *min_nallocs_ret, size_t *max_nallocs_ret) {
	size_t min_nallocs = 1;
	size_t max_nallocs = 1;

	if (sec_size_supported(sec, size)) {
		/*
		 * This attempts to fill up to 1/SEC_MAX_BYTES_DIV of the SEC.
		 * If we go much over that, we might cause purging.
		 * This is mainly an issue when max_bytes is small (256K)
		 * and size is large. For larger max_bytes, we will
		 * almost always end up with SEC_MAX_NALLOCS.
		 */
		size_t nallocs = sec->opts.max_bytes / size / SEC_MAX_BYTES_DIV;
		nallocs = max_zu(nallocs, SEC_MIN_NALLOCS);
		min_nallocs = SEC_MIN_NALLOCS;
		max_nallocs = min_zu(nallocs, SEC_MAX_NALLOCS);
	}

	/* post-conditions */
	assert(1 <= min_nallocs);
	assert(min_nallocs <= max_nallocs);
	assert(max_nallocs <= SEC_MAX_NALLOCS);

	*min_nallocs_ret = min_nallocs;
	*max_nallocs_ret = max_nallocs;
}

#define SEC_BUDGET_MIN_BYTES     ((size_t)256 * 1024)
#define SEC_CLOCK_REF_MAX        7U
#define SEC_CLOCK_MAX_STEPS      4096U
#define SEC_BUDGET_EPOCH_OPS     2048U
#define SEC_BUDGET_GROW_MISSES   102U
#define SEC_BUDGET_SHRINK_MISSES 40U
#define SEC_CLASS_GROW_MIN_OPS   256U
#define SEC_CLASS_GROW_PCT       5U
#define SEC_CLASS_SHRINK_PCT     1U
#define SEC_CLASS_SHRINK_STREAK  3U
#define SEC_SYNC_BATCH_BYTES     ((ssize_t)64 * 1024)
#define SEC_OPS_BATCH            64U

/* Stack-local batch captured under bin->mtx and applied AFTER unlock. */
typedef struct {
	ssize_t bytes_delta;
	size_t  ops;
	size_t  misses;
	size_t  evicts;
	size_t  lock_ops;
	size_t  lock_cont;
} sec_batch_t;

static inline void
sec_batch_init(sec_batch_t *b) {
	b->bytes_delta = 0;
	b->ops = 0;
	b->misses = 0;
	b->evicts = 0;
	b->lock_ops = 0;
	b->lock_cont = 0;
}

static inline sec_bin_t *
sec_class_bin(const sec_t *sec, pszind_t pszind, unsigned shard) {
	assert(shard < sec->opts.nshards);
	assert(pszind < sec->npsizes);
	/* Shard-major indexing keeps shards of the same size class ~1.5 KiB apart. */
	return &sec->bins[(size_t)shard * sec->npsizes + pszind];
}

static inline size_t
sec_budget_hard_max(const sec_t *sec) {
	return sec->opts.nshards * (size_t)sec->npsizes * sec->opts.max_bytes;
}

static inline size_t
sec_budget_min(const sec_t *sec) {
	size_t base_floor = max_zu(SEC_BUDGET_MIN_BYTES,
	    sec->opts.max_alloc * SEC_MAX_NALLOCS);
	return min_zu(base_floor, sec_budget_hard_max(sec));
}

static inline size_t
sec_budget_max(const sec_t *sec) {
	size_t hard = sec_budget_hard_max(sec);
	size_t ext = atomic_load_zu(&sec->budget_cap, ATOMIC_RELAXED);
	if (ext > 0) {
		size_t lo = sec_budget_min(sec);
		return min_zu(max_zu(ext, lo), hard);
	}
	return min_zu(sec->opts.nshards * sec->opts.max_bytes * 2, hard);
}

static inline size_t
sec_budget_cur(sec_t *sec) {
	size_t hi = sec_budget_max(sec);
	size_t b = atomic_load_zu(&sec->budget_cur, ATOMIC_RELAXED);
	if (unlikely(b == 0)) {
		b = sec_budget_min(sec);
		atomic_store_zu(&sec->budget_cur, b, ATOMIC_RELAXED);
	} else if (unlikely(b > hi)) {
		b = hi;
		atomic_store_zu(&sec->budget_cur, b, ATOMIC_RELAXED);
	}
	return b;
}

/* Pure L1-local updates under bin->mtx: ZERO shared atomics while locked! */
static inline void
sec_bin_bytes_accum_locked(
    sec_bin_t *bin, sec_batch_t *out, ssize_t delta, bool force) {
	bin->bytes_delta += delta;
	if (force || bin->bytes_delta >= SEC_SYNC_BATCH_BYTES
	    || bin->bytes_delta <= -SEC_SYNC_BATCH_BYTES) {
		out->bytes_delta += bin->bytes_delta;
		bin->bytes_delta = 0;
	}
}

static inline void
sec_bin_epoch_accum_locked(
    sec_bin_t *bin, sec_batch_t *out, bool is_miss, bool is_evict) {
	bin->ops_batch++;
	if (is_miss) {
		bin->misses_batch++;
	}
	if (is_evict) {
		bin->evicts_batch++;
	}
	if (unlikely(bin->ops_batch >= SEC_OPS_BATCH)) {
		out->ops += bin->ops_batch;
		out->misses += bin->misses_batch;
		out->evicts += bin->evicts_batch;
		bin->ops_batch = 0;
		bin->misses_batch = 0;
		bin->evicts_batch = 0;
	}
}

static inline void
sec_bin_lock_accum_locked(sec_t *sec, sec_class_t *cls, sec_bin_t *bin,
    sec_batch_t *out, bool contended) {
	if (sec->opts.nshards <= 1) {
		return;
	}
	bin->lock_ops_batch++;
	if (contended) {
		bin->lock_cont_batch++;
	}
	if (unlikely(bin->lock_ops_batch >= SEC_OPS_BATCH)) {
		out->lock_ops += bin->lock_ops_batch;
		out->lock_cont += bin->lock_cont_batch;
		bin->lock_ops_batch = 0;
		bin->lock_cont_batch = 0;
	}
}

/* Applied AFTER malloc_mutex_unlock(&bin->mtx): returns true if bytes_total > budget! */
static inline size_t
sec_bytes_total_apply(sec_t *sec, ssize_t delta) {
	if (delta > 0) {
		return atomic_fetch_add_zu(&sec->bytes_total, (size_t)delta,
		           ATOMIC_RELAXED) + (size_t)delta;
	} else if (delta < 0) {
		size_t mag = (size_t)(-delta);
		size_t cur = atomic_load_zu(&sec->bytes_total, ATOMIC_RELAXED);
		while (cur > 0) {
			size_t next = (cur > mag) ? (cur - mag) : 0;
			if (atomic_compare_exchange_weak_zu(&sec->bytes_total,
			        &cur, next, ATOMIC_RELAXED, ATOMIC_RELAXED)) {
				return next;
			}
		}
		return 0;
	}
	return 0;
}

static bool
sec_apply_batch_unlocked(
    sec_t *sec, sec_class_t *cls, const sec_batch_t *b) {
	bool over_budget = false;
	if (unlikely(b->bytes_delta != 0)) {
		size_t total = sec_bytes_total_apply(sec, b->bytes_delta);
		if (b->bytes_delta > 0 && total > sec_budget_cur(sec)) {
			over_budget = true;
		}
	}
	if (unlikely(b->lock_ops > 0) && cls != NULL) {
		atomic_fetch_add_zu(&cls->trim_lock_ops, b->lock_ops,
		    ATOMIC_RELAXED);
		if (b->lock_cont > 0) {
			atomic_fetch_add_zu(&cls->trim_lock_contended,
			    b->lock_cont, ATOMIC_RELAXED);
		}
		if (atomic_load_u(&cls->active_nshards, ATOMIC_RELAXED)
		    < sec->opts.nshards) {
			if (b->lock_cont > 0) {
				atomic_fetch_add_zu(&cls->lock_contended,
				    b->lock_cont, ATOMIC_RELAXED);
			}
			size_t lops = atomic_fetch_add_zu(&cls->lock_ops,
			                  b->lock_ops, ATOMIC_RELAXED)
			    + b->lock_ops;
			if (lops >= SEC_CLASS_GROW_MIN_OPS
			    && atomic_exchange_zu(
			           &cls->lock_ops, 0, ATOMIC_RELAXED)
			        >= SEC_CLASS_GROW_MIN_OPS) {
				size_t lcont = atomic_exchange_zu(
				    &cls->lock_contended, 0, ATOMIC_RELAXED);
				if (lcont * 100 >= lops * SEC_CLASS_GROW_PCT) {
					unsigned cur = atomic_load_u(
					    &cls->active_nshards,
					    ATOMIC_RELAXED);
					if (cur < sec->opts.nshards) {
						unsigned next =
						    (unsigned)min_zu(
						        (size_t)(cur << 1),
						        sec->opts.nshards);
						atomic_compare_exchange_strong_u(
						    &cls->active_nshards, &cur,
						    next, ATOMIC_RELEASE,
						    ATOMIC_RELAXED);
					}
				}
			}
		}
	}
	if (unlikely(b->ops > 0)) {
		if (b->misses > 0) {
			atomic_fetch_add_zu(&sec->epoch_misses, b->misses,
			    ATOMIC_RELAXED);
		}
		if (b->evicts > 0) {
			atomic_fetch_add_zu(&sec->epoch_evicts, b->evicts,
			    ATOMIC_RELAXED);
		}
		size_t ops = atomic_fetch_add_zu(&sec->epoch_ops, b->ops,
		                 ATOMIC_RELAXED) + b->ops;
		if (ops >= SEC_BUDGET_EPOCH_OPS
		    && atomic_exchange_zu(&sec->epoch_ops, 0, ATOMIC_RELAXED)
		        >= SEC_BUDGET_EPOCH_OPS) {
			size_t misses = atomic_exchange_zu(&sec->epoch_misses,
			    0, ATOMIC_RELAXED);
			size_t evicts = atomic_exchange_zu(&sec->epoch_evicts,
			    0, ATOMIC_RELAXED);
			size_t cur = sec_budget_cur(sec);
			size_t lo = sec_budget_min(sec);
			size_t hi = sec_budget_max(sec);
			size_t live = atomic_load_zu(&sec->bytes_total,
			    ATOMIC_RELAXED);

			if (evicts > 0 && misses > SEC_BUDGET_GROW_MISSES
			    && cur < hi) {
				size_t next = (cur <= (hi >> 1)) ? (cur << 1)
				                                 : hi;
				atomic_store_zu(&sec->budget_cur,
				    max_zu(next, lo), ATOMIC_RELAXED);
			} else if (evicts == 0
			    && misses < SEC_BUDGET_SHRINK_MISSES
			    && live < (cur >> 1) && cur > lo) {
				size_t next = cur - (cur >> 2);
				atomic_store_zu(&sec->budget_cur,
				    max_zu(next, lo), ATOMIC_RELAXED);
			}
		}
	}
	return over_budget;
}

static edata_t *
sec_bin_alloc_locked(
    tsdn_t *tsdn, sec_t *sec, sec_bin_t *bin, size_t size, sec_batch_t *batch) {
	malloc_mutex_assert_owner(tsdn, &bin->mtx);
	edata_t *edata = edata_list_active_first(&bin->freelist);
	if (edata != NULL) {
		edata_list_active_remove(&bin->freelist, edata);
		size_t sz = edata_size_get(edata);
		assert(sz == size);
		size_t bytes_cur = atomic_load_zu(
		    &bin->bytes_cur, ATOMIC_RELAXED);
		assert(sz <= bytes_cur);
		bytes_cur -= sz;
		if (edata_pinned_get(edata)) {
			size_t bytes_pinned_cur = atomic_load_zu(
			    &bin->bytes_pinned_cur, ATOMIC_RELAXED);
			assert(sz <= bytes_pinned_cur);
			bytes_pinned_cur -= sz;
			atomic_store_zu(&bin->bytes_pinned_cur,
			    bytes_pinned_cur, ATOMIC_RELAXED);
		}
		atomic_store_zu(&bin->bytes_cur, bytes_cur, ATOMIC_RELAXED);
		sec_bin_bytes_accum_locked(bin, batch, -(ssize_t)sz, false);
		uint32_t ref = atomic_load_u32(&bin->clock_ref, ATOMIC_RELAXED);
		if (ref < SEC_CLOCK_REF_MAX) {
			atomic_store_u32(&bin->clock_ref, ref + 1U,
			    ATOMIC_RELAXED);
		}
		atomic_load_add_store_zu(&bin->nhits, 1);
		sec_bin_epoch_accum_locked(bin, batch, false, false);
	}
	return edata;
}

static edata_t *
sec_multishard_trylock_alloc(tsdn_t *tsdn, sec_t *sec, sec_class_t *cls,
    pszind_t pszind, unsigned nsh, size_t size, uint8_t shard) {
	unsigned    home = shard % nsh;
	unsigned    cur_shard = home;
	bool        saw_cont = false;
	sec_bin_t  *bin;
	sec_batch_t batch;
	sec_batch_init(&batch);

	for (unsigned i = 0; i < nsh; ++i) {
		bin = sec_class_bin(sec, pszind, cur_shard);
		if (atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED) != 0) {
			if (!malloc_mutex_trylock(tsdn, &bin->mtx)) {
				edata_t *edata = sec_bin_alloc_locked(
				    tsdn, sec, bin, size, &batch);
				sec_bin_lock_accum_locked(
				    sec, cls, bin, &batch, saw_cont);
				malloc_mutex_unlock(tsdn, &bin->mtx);
				if (unlikely(batch.bytes_delta != 0
				    || batch.ops != 0
				    || batch.lock_ops != 0)) {
					sec_apply_batch_unlocked(
					    sec, cls, &batch);
					sec_batch_init(&batch);
				}
				if (edata != NULL) {
					return edata;
				}
			} else {
				saw_cont = true;
			}
		}
		cur_shard++;
		if (cur_shard == nsh) {
			cur_shard = 0;
		}
	}
	bin = sec_class_bin(sec, pszind, home);
	bool contended = malloc_mutex_lock_contended(tsdn, &bin->mtx);
	edata_t *edata = sec_bin_alloc_locked(tsdn, sec, bin, size, &batch);
	if (edata == NULL) {
		atomic_load_add_store_zu(&bin->nmisses, 1);
		sec_bin_epoch_accum_locked(bin, &batch, true, false);
	}
	sec_bin_lock_accum_locked(
	    sec, cls, bin, &batch, saw_cont || contended);
	malloc_mutex_unlock(tsdn, &bin->mtx);
	if (unlikely(batch.bytes_delta != 0 || batch.ops != 0
	    || batch.lock_ops != 0)) {
		sec_apply_batch_unlocked(sec, cls, &batch);
	}
	return edata;
}

edata_t *
sec_alloc(tsdn_t *tsdn, sec_t *sec, size_t size, uint8_t shard) {
	assert(sec_size_supported(sec, size));
	assert((size & PAGE_MASK) == 0);
	pszind_t pszind = sz_psz2ind(size);
	assert(pszind < sec->npsizes);

	sec_class_t *cls = &sec->classes[pszind];
	unsigned     nsh = atomic_load_u(&cls->active_nshards, ATOMIC_ACQUIRE);
	if (nsh == 1) {
		sec_batch_t batch;
		sec_batch_init(&batch);
		sec_bin_t *bin = sec_class_bin(sec, pszind, 0);
		bool       contended = malloc_mutex_lock_contended(
                    tsdn, &bin->mtx);
		edata_t *edata = sec_bin_alloc_locked(
		    tsdn, sec, bin, size, &batch);
		if (edata == NULL) {
			atomic_load_add_store_zu(&bin->nmisses, 1);
			sec_bin_epoch_accum_locked(bin, &batch, true, false);
		}
		sec_bin_lock_accum_locked(sec, cls, bin, &batch, contended);
		malloc_mutex_unlock(tsdn, &bin->mtx);
		if (unlikely(batch.bytes_delta != 0 || batch.ops != 0
		    || batch.lock_ops != 0)) {
			sec_apply_batch_unlocked(sec, cls, &batch);
		}
		return edata;
	}
	return sec_multishard_trylock_alloc(
	    tsdn, sec, cls, pszind, nsh, size, shard);
}

static void
sec_bin_dalloc_locked(tsdn_t *tsdn, sec_t *sec, sec_bin_t *bin, unsigned nsh,
    size_t size, edata_list_active_t *dalloc_list, sec_batch_t *batch) {
	malloc_mutex_assert_owner(tsdn, &bin->mtx);
	edata_t *edata = edata_list_active_first(dalloc_list);
	assert(edata != NULL);
	assert(size == edata_size_get(edata));
	edata_list_active_remove(dalloc_list, edata);
	edata_list_active_prepend(&bin->freelist, edata);

	size_t bytes_cur = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	size_t bytes_pinned_cur = atomic_load_zu(
	    &bin->bytes_pinned_cur, ATOMIC_RELAXED);
	bytes_cur += size;
	if (edata_pinned_get(edata)) {
		bytes_pinned_cur += size;
	}
	size_t class_per_bin_max = (sec->opts.nshards * sec->opts.max_bytes)
	    / nsh;
	size_t bin_cap = min_zu(class_per_bin_max, sec_budget_cur(sec));
	if (bytes_cur <= bin_cap) {
		atomic_store_zu(&bin->bytes_pinned_cur, bytes_pinned_cur,
		    ATOMIC_RELAXED);
		atomic_store_zu(&bin->bytes_cur, bytes_cur, ATOMIC_RELAXED);
		sec_bin_bytes_accum_locked(bin, batch, (ssize_t)size, false);
		atomic_load_add_store_zu(&bin->ndalloc_noflush, 1);
		return;
	}
	atomic_load_add_store_zu(&bin->ndalloc_flush, 1);
	size_t bytes_target = bin_cap - (bin_cap >> 2);
	size_t fl_bytes = 0;
	while (bytes_cur > bytes_target
	    && !edata_list_active_empty(&bin->freelist)) {
		edata_t *cur = edata_list_active_last(&bin->freelist);
		size_t   sz = edata_size_get(cur);
		assert(sz <= bytes_cur && sz > 0);
		bytes_cur -= sz;
		fl_bytes += sz;
		if (edata_pinned_get(cur)) {
			assert(sz <= bytes_pinned_cur);
			bytes_pinned_cur -= sz;
		}
		edata_list_active_remove(&bin->freelist, cur);
		edata_list_active_append(dalloc_list, cur);
	}
	atomic_store_zu(&bin->bytes_pinned_cur, bytes_pinned_cur,
	    ATOMIC_RELAXED);
	atomic_store_zu(&bin->bytes_cur, bytes_cur, ATOMIC_RELAXED);
	sec_bin_bytes_accum_locked(
	    bin, batch, (ssize_t)size - (ssize_t)fl_bytes, true);
	sec_bin_epoch_accum_locked(bin, batch, false, true);
}

static void
sec_clock_evict(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *dalloc_list) {
	if (atomic_load_b(&sec->evicting, ATOMIC_RELAXED)
	    || atomic_exchange_b(&sec->evicting, true, ATOMIC_ACQUIRE)) {
		return;
	}
	size_t budget = sec_budget_cur(sec);
	/*
	 * Recompute exact live bytes across all bins under the single-evictor
	 * guard: eliminates false evictions from transient unlocked-batch lag
	 * (especially when PAGE >= SEC_SYNC_BATCH_BYTES) and self-heals any
	 * relaxed-atomic drift in sec->bytes_total.
	 */
	size_t exact_total = 0;
	size_t ntotal_bins = sec->opts.nshards * (size_t)sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		exact_total += atomic_load_zu(
		    &sec->bins[i].bytes_cur, ATOMIC_RELAXED);
	}
	atomic_store_zu(&sec->bytes_total, exact_total, ATOMIC_RELAXED);
	if (exact_total <= budget) {
		atomic_store_b(&sec->evicting, false, ATOMIC_RELEASE);
		return;
	}
	size_t target = budget - (budget >> 3);
	size_t to_evict = exact_total - target;
	size_t active_total = 0;
	for (pszind_t p = 0; p < sec->npsizes; p++) {
		active_total += atomic_load_u(
		    &sec->classes[p].active_nshards, ATOMIC_RELAXED);
	}
	if (active_total == 0) {
		atomic_store_b(&sec->evicting, false, ATOMIC_RELEASE);
		return;
	}
	size_t      evicted = 0;
	sec_batch_t batch;
	sec_batch_init(&batch);
	size_t max_steps = min_zu(
	    active_total * (SEC_CLOCK_REF_MAX + 2U), SEC_CLOCK_MAX_STEPS);
	for (size_t step = 0; step < max_steps && evicted < to_evict; step++) {
		uint32_t   slot = (sec->clock_hand++) % (uint32_t)active_total;
		sec_bin_t *b = NULL;
		for (pszind_t p = 0; p < sec->npsizes; p++) {
			unsigned nsh = atomic_load_u(
			    &sec->classes[p].active_nshards, ATOMIC_RELAXED);
			if (slot < nsh) {
				b = sec_class_bin(sec, p, slot);
				break;
			}
			slot -= nsh;
		}
		if (b == NULL
		    || atomic_load_zu(&b->bytes_cur, ATOMIC_RELAXED) == 0) {
			continue;
		}
		uint32_t ref = atomic_load_u32(&b->clock_ref, ATOMIC_RELAXED);
		if (ref != 0U) {
			atomic_store_u32(&b->clock_ref, ref - 1U,
			    ATOMIC_RELAXED);
			continue;
		}
		if (malloc_mutex_trylock(tsdn, &b->mtx)) {
			continue;
		}
		size_t bcur = atomic_load_zu(&b->bytes_cur, ATOMIC_RELAXED);
		if (bcur > 0
		    && atomic_load_u32(&b->clock_ref, ATOMIC_RELAXED) == 0U) {
			size_t bpin = atomic_load_zu(
			    &b->bytes_pinned_cur, ATOMIC_RELAXED);
			size_t want = min_zu(bcur, to_evict - evicted);
			size_t bev = 0;
			while (bcur > 0 && bev < want
			    && !edata_list_active_empty(&b->freelist)) {
				edata_t *e = edata_list_active_last(
				    &b->freelist);
				size_t esz = edata_size_get(e);
				bcur -= esz;
				bev += esz;
				if (edata_pinned_get(e)) {
					assert(esz <= bpin);
					bpin -= esz;
				}
				edata_list_active_remove(&b->freelist, e);
				edata_list_active_append(dalloc_list, e);
			}
			atomic_store_zu(&b->bytes_cur, bcur, ATOMIC_RELAXED);
			atomic_store_zu(&b->bytes_pinned_cur, bpin,
			    ATOMIC_RELAXED);
			if (bev > 0) {
				sec_bin_bytes_accum_locked(
				    b, &batch, -(ssize_t)bev, true);
				atomic_load_add_store_zu(&b->ndalloc_flush, 1);
				sec_bin_epoch_accum_locked(
				    b, &batch, false, true);
				evicted += bev;
			}
		}
		malloc_mutex_unlock(tsdn, &b->mtx);
	}
	if (batch.bytes_delta != 0 || batch.ops != 0) {
		sec_apply_batch_unlocked(sec, NULL, &batch);
	}
	atomic_store_b(&sec->evicting, false, ATOMIC_RELEASE);
}

static void
sec_multishard_trylock_dalloc(tsdn_t *tsdn, sec_t *sec, sec_class_t *cls,
    pszind_t pszind, unsigned nsh, size_t size,
    edata_list_active_t *dalloc_list, uint8_t shard, sec_batch_t *batch) {
	unsigned home = shard % nsh;
	unsigned cur_shard = home;
	for (unsigned i = 0; i < nsh; ++i) {
		sec_bin_t *bin = sec_class_bin(sec, pszind, cur_shard);
		if (!malloc_mutex_trylock(tsdn, &bin->mtx)) {
			sec_bin_dalloc_locked(
			    tsdn, sec, bin, nsh, size, dalloc_list, batch);
			sec_bin_lock_accum_locked(
			    sec, cls, bin, batch, i > 0);
			malloc_mutex_unlock(tsdn, &bin->mtx);
			return;
		}
		cur_shard++;
		if (cur_shard == nsh) {
			cur_shard = 0;
		}
	}
	sec_bin_t *bin = sec_class_bin(sec, pszind, home);
	malloc_mutex_lock(tsdn, &bin->mtx);
	sec_bin_dalloc_locked(tsdn, sec, bin, nsh, size, dalloc_list, batch);
	sec_bin_lock_accum_locked(sec, cls, bin, batch, true);
	malloc_mutex_unlock(tsdn, &bin->mtx);
}

void
sec_dalloc(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *dalloc_list,
    uint8_t shard) {
	edata_t *edata = edata_list_active_first(dalloc_list);
	size_t   size = edata_size_get(edata);
	assert(sec_size_supported(sec, size));
	pszind_t pszind = sz_psz2ind(size);
	assert(pszind < sec->npsizes);

	sec_batch_t batch;
	sec_batch_init(&batch);
	sec_class_t *cls = &sec->classes[pszind];
	unsigned     nsh = atomic_load_u(&cls->active_nshards, ATOMIC_ACQUIRE);
	if (nsh == 1) {
		sec_bin_t *bin = sec_class_bin(sec, pszind, 0);
		bool       contended = malloc_mutex_lock_contended(
                    tsdn, &bin->mtx);
		sec_bin_dalloc_locked(
		    tsdn, sec, bin, 1U, size, dalloc_list, &batch);
		sec_bin_lock_accum_locked(sec, cls, bin, &batch, contended);
		malloc_mutex_unlock(tsdn, &bin->mtx);
	} else {
		sec_multishard_trylock_dalloc(tsdn, sec, cls, pszind, nsh,
		    size, dalloc_list, shard, &batch);
	}
	/*
	 * Zero shared cacheline traffic on ~94% of dallocs! Only touch sec_t
	 * and check clock eviction when this bin flushed a batch.
	 */
	if (unlikely(batch.bytes_delta != 0 || batch.ops != 0
	    || batch.lock_ops != 0)) {
		if (sec_apply_batch_unlocked(sec, cls, &batch)) {
			sec_clock_evict(tsdn, sec, dalloc_list);
		}
	}
}

static void
sec_list_pinned_bytes_get(
    edata_list_active_t *list, size_t size, size_t *pinned_bytes) {
	*pinned_bytes = 0;
	edata_t *edata;
	ql_foreach (edata, &list->head, ql_link_active) {
		if (edata_pinned_get(edata)) {
			*pinned_bytes += size;
		}
	}
}

void
sec_fill(tsdn_t *tsdn, sec_t *sec, size_t size, edata_list_active_t *result,
    size_t nallocs, uint8_t shard) {
	assert(sec_size_supported(sec, size));
	assert((size & PAGE_MASK) == 0);
	assert(nallocs > 0);
	pszind_t pszind = sz_psz2ind(size);
	assert(pszind < sec->npsizes);

	sec_batch_t  batch;
	sec_batch_init(&batch);
	sec_class_t *cls = &sec->classes[pszind];
	unsigned     nsh = atomic_load_u(&cls->active_nshards, ATOMIC_ACQUIRE);
	sec_bin_t   *bin = sec_class_bin(sec, pszind, shard % nsh);
	malloc_mutex_assert_not_owner(tsdn, &bin->mtx);
	malloc_mutex_lock(tsdn, &bin->mtx);
	size_t bytes_cur = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	size_t bytes_pinned_cur = atomic_load_zu(
	    &bin->bytes_pinned_cur, ATOMIC_RELAXED);
	size_t new_cached_bytes = nallocs * size;
	size_t class_per_bin_max = (sec->opts.nshards * sec->opts.max_bytes)
	    / nsh;
	size_t bin_cap = min_zu(class_per_bin_max, sec_budget_cur(sec));
	if (bytes_cur + new_cached_bytes <= bin_cap) {
		assert(!edata_list_active_empty(result));
		size_t new_cached_pinned_bytes;
		sec_list_pinned_bytes_get(
		    result, size, &new_cached_pinned_bytes);
		bytes_pinned_cur += new_cached_pinned_bytes;
		edata_list_active_concat(&bin->freelist, result);
		atomic_store_zu(&bin->bytes_pinned_cur, bytes_pinned_cur,
		    ATOMIC_RELAXED);
		atomic_store_zu(&bin->bytes_cur, bytes_cur + new_cached_bytes,
		    ATOMIC_RELAXED);
		sec_bin_bytes_accum_locked(
		    bin, &batch, (ssize_t)new_cached_bytes, false);
	} else {
		atomic_load_add_store_zu(&bin->noverfills, 1);
		size_t added = 0;
		while (bytes_cur + size <= bin_cap) {
			edata_t *edata = edata_list_active_first(result);
			if (edata == NULL) {
				break;
			}
			edata_list_active_remove(result, edata);
			assert(size == edata_size_get(edata));
			edata_list_active_append(&bin->freelist, edata);
			bytes_cur += size;
			added += size;
			if (edata_pinned_get(edata)) {
				bytes_pinned_cur += size;
			}
		}
		atomic_store_zu(&bin->bytes_pinned_cur, bytes_pinned_cur,
		    ATOMIC_RELAXED);
		atomic_store_zu(&bin->bytes_cur, bytes_cur, ATOMIC_RELAXED);
		if (added > 0) {
			sec_bin_bytes_accum_locked(
			    bin, &batch, (ssize_t)added, false);
		}
	}
	malloc_mutex_unlock(tsdn, &bin->mtx);
	if (unlikely(batch.bytes_delta != 0)) {
		sec_apply_batch_unlocked(sec, NULL, &batch);
	}
}

void
sec_flush(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *to_flush) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_lock(tsdn, &bin->mtx);
		size_t bytes_cur = atomic_load_zu(
		    &bin->bytes_cur, ATOMIC_RELAXED);
		ssize_t flush_d = bin->bytes_delta - (ssize_t)bytes_cur;
		bin->bytes_delta = 0;
		atomic_store_zu(&bin->bytes_cur, 0, ATOMIC_RELAXED);
		atomic_store_zu(&bin->bytes_pinned_cur, 0, ATOMIC_RELAXED);
		atomic_store_u32(&bin->clock_ref, 0U, ATOMIC_RELAXED);
		edata_list_active_concat(to_flush, &bin->freelist);
		malloc_mutex_unlock(tsdn, &bin->mtx);
		if (flush_d != 0) {
			sec_bytes_total_apply(sec, flush_d);
		}
	}
}

static inline size_t
sec_bin_ops_get(const sec_bin_t *bin) {
	return atomic_load_zu(&bin->nhits, ATOMIC_RELAXED)
	    + atomic_load_zu(&bin->nmisses, ATOMIC_RELAXED)
	    + atomic_load_zu(&bin->ndalloc_flush, ATOMIC_RELAXED)
	    + atomic_load_zu(&bin->ndalloc_noflush, ATOMIC_RELAXED);
}

static void
sec_bin_try_trim(tsdn_t *tsdn, sec_t *sec, sec_bin_t *bin,
    edata_list_active_t *to_flush) {
	/*
	 * Lock-free fast skip: empty bins have nothing to trim, and bins that
	 * saw any allocation or free since the last sweep are active.
	 */
	if (atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED) == 0) {
		return;
	}
	size_t ops = sec_bin_ops_get(bin);
	size_t prev_ops = atomic_load_zu(&bin->last_trim_ops, ATOMIC_RELAXED);
	if (ops != prev_ops) {
		atomic_store_zu(&bin->last_trim_ops, ops, ATOMIC_RELAXED);
		return;
	}
	if (malloc_mutex_trylock(tsdn, &bin->mtx)) {
		return;
	}
	size_t bytes = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	size_t pinned = atomic_load_zu(&bin->bytes_pinned_cur, ATOMIC_RELAXED);
	if (bytes == 0 || sec_bin_ops_get(bin) != prev_ops) {
		atomic_store_zu(&bin->last_trim_ops, sec_bin_ops_get(bin),
		    ATOMIC_RELAXED);
		malloc_mutex_unlock(tsdn, &bin->mtx);
		return;
	}
	/*
	 * Truly inactive bin (0 ops across the interval): return half of its
	 * cached bytes, rounded up to whole extents (so a single remaining
	 * extent drains on the next idle sweep).
	 */
	size_t orig_bytes = bytes;
	size_t trim = bytes - (bytes >> 1);
	size_t target = bytes - trim;
	while (bytes > target) {
		edata_t *edata = edata_list_active_last(&bin->freelist);
		size_t   size = edata_size_get(edata);
		bytes -= size;
		if (edata_pinned_get(edata)) {
			pinned -= size;
		}
		edata_list_active_remove(&bin->freelist, edata);
		edata_list_active_append(to_flush, edata);
	}
	ssize_t trim_d = bin->bytes_delta - (ssize_t)(orig_bytes - bytes);
	bin->bytes_delta = 0;
	atomic_store_zu(&bin->bytes_cur, bytes, ATOMIC_RELAXED);
	atomic_store_zu(&bin->bytes_pinned_cur, pinned, ATOMIC_RELAXED);
	atomic_store_u32(&bin->clock_ref, 0U, ATOMIC_RELAXED);
	malloc_mutex_unlock(tsdn, &bin->mtx);
	if (trim_d != 0) {
		sec_bytes_total_apply(sec, trim_d);
	}
}

static void
sec_bin_try_drain_retired(tsdn_t *tsdn, sec_t *sec, sec_bin_t *bin,
    edata_list_active_t *to_flush) {
	if (atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED) == 0) {
		return;
	}
	if (malloc_mutex_trylock(tsdn, &bin->mtx)) {
		return;
	}
	size_t bytes = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	ssize_t drain_d = bin->bytes_delta - (ssize_t)bytes;
	bin->bytes_delta = 0;
	atomic_store_zu(&bin->bytes_cur, 0, ATOMIC_RELAXED);
	atomic_store_zu(&bin->bytes_pinned_cur, 0, ATOMIC_RELAXED);
	atomic_store_u32(&bin->clock_ref, 0U, ATOMIC_RELAXED);
	edata_list_active_concat(to_flush, &bin->freelist);
	malloc_mutex_unlock(tsdn, &bin->mtx);
	if (drain_d != 0) {
		sec_bytes_total_apply(sec, drain_d);
	}
}

void
sec_trim(tsdn_t *tsdn, sec_t *sec, edata_list_active_t *to_flush) {
	if (!sec_is_used(sec)) {
		return;
	}
	for (pszind_t p = 0; p < sec->npsizes; p++) {
		sec_class_t *cls = &sec->classes[p];
		unsigned nsh = atomic_load_u(
		    &cls->active_nshards, ATOMIC_RELAXED);
		size_t lops = atomic_exchange_zu(
		    &cls->trim_lock_ops, 0, ATOMIC_RELAXED);
		size_t lcont = atomic_exchange_zu(
		    &cls->trim_lock_contended, 0, ATOMIC_RELAXED);
		if (nsh > 1U) {
			if (lops == 0
			    || lcont * 100 < lops * SEC_CLASS_SHRINK_PCT) {
				cls->low_cont_streak++;
				if (cls->low_cont_streak
				    >= SEC_CLASS_SHRINK_STREAK) {
					unsigned next = ((nsh >> 1) > 1U ? (nsh >> 1) : 1U);
					atomic_store_u(&cls->active_nshards,
					    next, ATOMIC_RELEASE);
					cls->low_cont_streak = 0;
					nsh = next;
				}
			} else {
				cls->low_cont_streak = 0;
			}
		} else {
			cls->low_cont_streak = 0;
		}
		for (unsigned s = 0; s < nsh; s++) {
			sec_bin_try_trim(tsdn, sec,
			    sec_class_bin(sec, p, s), to_flush);
		}
		/*
		 * Drain any extents remaining in retired shards (including any
		 * stragglers placed by threads racing with active_nshards).
		 */
		for (unsigned s = nsh; s < sec->opts.nshards; s++) {
			sec_bin_try_drain_retired(tsdn, sec,
			    sec_class_bin(sec, p, s), to_flush);
		}
	}
	size_t cur = sec_budget_cur(sec);
	size_t lo = sec_budget_min(sec);
	size_t live = atomic_load_zu(&sec->bytes_total, ATOMIC_RELAXED);
	if (cur > lo && live < (cur >> 1)) {
		size_t next = cur - (cur >> 2);
		atomic_store_zu(&sec->budget_cur, max_zu(next, lo),
		    ATOMIC_RELAXED);
	}
}

static void
sec_bin_bytes_get(const sec_bin_t *bin, size_t *bytes, size_t *bytes_pinned) {
	*bytes = atomic_load_zu(&bin->bytes_cur, ATOMIC_RELAXED);
	*bytes_pinned = atomic_load_zu(
	    &bin->bytes_pinned_cur, ATOMIC_RELAXED);
	*bytes_pinned = min_zu(*bytes_pinned, *bytes);
}

static void
sec_stats_merge_bin(
    const sec_bin_t *bin, pszind_t pszind, sec_pszind_stats_t *stats) {
	size_t bytes;
	size_t bytes_pinned;
	sec_bin_bytes_get(bin, &bytes, &bytes_pinned);

	stats->bytes += bytes;
	stats->bytes_pinned += bytes_pinned;
	size_t size = sz_pind2sz(pszind);
	stats->nextents += bytes / size;
	stats->nextents_pinned += bytes_pinned / size;
}

void
sec_stats_merge(tsdn_t *tsdn, const sec_t *sec, sec_stats_t *stats) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		size_t bytes;
		size_t bytes_pinned;
		sec_bin_bytes_get(bin, &bytes, &bytes_pinned);
		stats->bytes += bytes;
		stats->bytes_pinned += bytes_pinned;
		stats->total.nmisses +=
		    atomic_load_zu(&bin->nmisses, ATOMIC_RELAXED);
		stats->total.nhits +=
		    atomic_load_zu(&bin->nhits, ATOMIC_RELAXED);
		stats->total.ndalloc_flush +=
		    atomic_load_zu(&bin->ndalloc_flush, ATOMIC_RELAXED);
		stats->total.ndalloc_noflush +=
		    atomic_load_zu(&bin->ndalloc_noflush, ATOMIC_RELAXED);
		stats->total.noverfills +=
		    atomic_load_zu(&bin->noverfills, ATOMIC_RELAXED);
	}
}

void
sec_stats_merge_pszind(tsdn_t *tsdn, const sec_t *sec, pszind_t pszind,
    sec_pszind_stats_t *stats) {
	if (!sec_is_used(sec) || pszind >= sec->npsizes) {
		return;
	}

	for (size_t shard = 0; shard < sec->opts.nshards; shard++) {
		size_t ind = shard * sec->npsizes + pszind;
		assert(ind < sec->npsizes * sec->opts.nshards);
		sec_stats_merge_bin(&sec->bins[ind], pszind, stats);
	}
}

void
sec_mutex_stats_read(
    tsdn_t *tsdn, sec_t *sec, mutex_prof_data_t *mutex_prof_data) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_lock(tsdn, &bin->mtx);
		malloc_mutex_prof_accum(tsdn, mutex_prof_data, &bin->mtx);
		malloc_mutex_unlock(tsdn, &bin->mtx);
	}
}

void
sec_mutex_stats_reset(tsdn_t *tsdn, sec_t *sec) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (pszind_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_lock(tsdn, &bin->mtx);
		malloc_mutex_prof_data_reset(tsdn, &bin->mtx);
		malloc_mutex_unlock(tsdn, &bin->mtx);
	}
}

void
sec_prefork2(tsdn_t *tsdn, sec_t *sec) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_prefork(tsdn, &bin->mtx);
	}
}

void
sec_postfork_parent(tsdn_t *tsdn, sec_t *sec) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_postfork_parent(tsdn, &bin->mtx);
	}
}

void
sec_postfork_child(tsdn_t *tsdn, sec_t *sec) {
	if (!sec_is_used(sec)) {
		return;
	}
	size_t ntotal_bins = sec->opts.nshards * sec->npsizes;
	for (size_t i = 0; i < ntotal_bins; i++) {
		sec_bin_t *bin = &sec->bins[i];
		malloc_mutex_postfork_child(tsdn, &bin->mtx);
	}
}
