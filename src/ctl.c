#include "jemalloc/internal/jemalloc_preamble.h"

#include "jemalloc/internal/hpa_shard_set.h"

#include "jemalloc/internal/arena.h"
#include "jemalloc/internal/arena_inlines.h"
#include "jemalloc/internal/arenas_management.h"
#include "jemalloc/internal/assert.h"
#include "jemalloc/internal/background_thread.h"
#include "jemalloc/internal/background_thread_inlines.h"
#include "jemalloc/internal/ctl.h"
#include "jemalloc/internal/extent_dss.h"
#include "jemalloc/internal/extent_mmap.h"
#include "jemalloc/internal/inspect.h"
#include "jemalloc/internal/jemalloc_internal_inlines_a.h"
#include "jemalloc/internal/mutex.h"
#include "jemalloc/internal/nstime.h"
#include "jemalloc/internal/peak_event.h"
#include "jemalloc/internal/prof.h"
#include "jemalloc/internal/prof_data.h"
#include "jemalloc/internal/prof_log.h"
#include "jemalloc/internal/prof_recent.h"
#include "jemalloc/internal/prof_stats.h"
#include "jemalloc/internal/prof_sys.h"
#include "jemalloc/internal/sc.h"
#include "jemalloc/internal/tcache.h"
#include "jemalloc/internal/tcache_inlines.h"
#include "jemalloc/internal/util.h"
#include "jemalloc/internal/witness.h"

/******************************************************************************/
/*
 * File layout.  Each section below is introduced by a matching banner comment
 * lower in the file; search the section text to jump to it.
 *
 *   Data
 *   Helpers for named and indexed nodes
 *   Function prototypes for non-inline static functions
 *   mallctl tree
 *   Arena stats accumulation
 *   ctl engine: arena indexing, refresh/init, lookup, boot/fork
 *   *_ctl() functions          (shared helpers + read-only generators)
 *   Top-level handlers          (version, epoch, background_thread)
 *   config.* handlers
 *   opt.* handlers
 *   thread.* handlers
 *   tcache.* handlers
 *   arena.<i>.* handlers
 *   arenas.* handlers
 *   prof.* and experimental.hooks.* handlers
 *   stats.* handlers          (+ index callbacks and experimental/prof.stats tail)
 */

/******************************************************************************/
/* Data. */

/*
 * ctl_mtx protects the following:
 * - ctl_stats->*
 */
static malloc_mutex_t ctl_mtx;
static bool           ctl_initialized;
static ctl_stats_t   *ctl_stats;
static ctl_arenas_t  *ctl_arenas;

/******************************************************************************/
/* Helpers for named and indexed nodes. */

static const ctl_named_node_t *
ctl_named_node(const ctl_node_t *node) {
	return ((node->named) ? (const ctl_named_node_t *)node : NULL);
}

static const ctl_named_node_t *
ctl_named_children(const ctl_named_node_t *node, size_t index) {
	const ctl_named_node_t *children = ctl_named_node(node->children);

	return (children ? &children[index] : NULL);
}

static const ctl_indexed_node_t *
ctl_indexed_node(const ctl_node_t *node) {
	return (!node->named ? (const ctl_indexed_node_t *)node : NULL);
}

/******************************************************************************/
/* Function prototypes for non-inline static functions. */

#define CTL_PROTO(n)                                                           \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen);

#define INDEX_PROTO(n)                                                         \
	static const ctl_named_node_t *n##_index(                              \
	    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i);

CTL_PROTO(version)
CTL_PROTO(epoch)
CTL_PROTO(background_thread)
CTL_PROTO(max_background_threads)
CTL_PROTO(timer_scale)
CTL_PROTO(thread_tcache_enabled)
CTL_PROTO(thread_tcache_max)
CTL_PROTO(thread_tcache_flush)
CTL_PROTO(thread_tcache_ncached_max_write)
CTL_PROTO(thread_tcache_ncached_max_read_sizeclass)
CTL_PROTO(thread_peak_read)
CTL_PROTO(thread_peak_reset)
CTL_PROTO(thread_prof_name)
CTL_PROTO(thread_prof_active)
CTL_PROTO(thread_arena)
CTL_PROTO(thread_allocated)
CTL_PROTO(thread_allocatedp)
CTL_PROTO(thread_deallocated)
CTL_PROTO(thread_deallocatedp)
CTL_PROTO(thread_idle)
CTL_PROTO(config_cache_oblivious)
CTL_PROTO(config_debug)
CTL_PROTO(config_fill)
CTL_PROTO(config_infallible_new)
CTL_PROTO(config_lazy_lock)
CTL_PROTO(config_malloc_conf)
CTL_PROTO(config_opt_safety_checks)
CTL_PROTO(config_prof)
CTL_PROTO(config_prof_libgcc)
CTL_PROTO(config_prof_libunwind)
CTL_PROTO(config_stats)
CTL_PROTO(config_utrace)
CTL_PROTO(config_xmalloc)
CTL_PROTO(opt_abort)
CTL_PROTO(opt_abort_conf)
#ifdef DYNAMIC_PAGE_SIZE
CTL_PROTO(opt_lg_page)
#endif /* DYNAMIC_PAGE_SIZE */
CTL_PROTO(opt_cache_oblivious)
CTL_PROTO(opt_debug_double_free_max_scan)
CTL_PROTO(opt_trust_madvise)
CTL_PROTO(opt_experimental_hpa_start_huge_if_thp_always)
CTL_PROTO(opt_experimental_hpa_enforce_hugify)
CTL_PROTO(opt_experimental_hpa_sec_trim)
CTL_PROTO(opt_confirm_conf)
CTL_PROTO(opt_hpa)
CTL_PROTO(opt_hpa_slab_max_alloc)
CTL_PROTO(opt_hpa_hugification_threshold)
CTL_PROTO(opt_hpa_hugify_delay_ms)
CTL_PROTO(opt_hpa_hugify_sync)
CTL_PROTO(opt_hpa_min_purge_interval_ms)
CTL_PROTO(opt_hpa_purge_threshold)
CTL_PROTO(opt_hpa_hugify_style)
CTL_PROTO(opt_hpa_dirty_mult)
CTL_PROTO(opt_hpa_sec_nshards)
CTL_PROTO(opt_hpa_sec_max_alloc)
CTL_PROTO(opt_hpa_sec_max_bytes)
CTL_PROTO(opt_hpa_shard_sets)
CTL_PROTO(hpa_nshard_sets)
CTL_PROTO(hpa_shard_sets_i_size_min)
CTL_PROTO(hpa_shard_sets_i_size_max)
CTL_PROTO(hpa_shard_sets_i_nshards)
INDEX_PROTO(hpa_shard_sets_i)
CTL_PROTO(opt_experimental_pac_sec_nshards)
CTL_PROTO(opt_experimental_pac_sec_max_alloc)
CTL_PROTO(opt_experimental_pac_sec_max_bytes)
CTL_PROTO(opt_huge_arena_pac_thp)
CTL_PROTO(opt_metadata_thp)
CTL_PROTO(opt_retain)
CTL_PROTO(opt_dss)
CTL_PROTO(opt_narenas)
CTL_PROTO(opt_percpu_arena)
CTL_PROTO(opt_oversize_threshold)
CTL_PROTO(opt_background_thread)
CTL_PROTO(opt_mutex_max_spin)
CTL_PROTO(opt_max_background_threads)
CTL_PROTO(opt_dirty_decay_ms)
CTL_PROTO(opt_muzzy_decay_ms)
CTL_PROTO(opt_stats_print)
CTL_PROTO(opt_stats_print_opts)
CTL_PROTO(opt_stats_interval)
CTL_PROTO(opt_stats_interval_opts)
CTL_PROTO(opt_junk)
CTL_PROTO(opt_zero)
CTL_PROTO(opt_utrace)
CTL_PROTO(opt_xmalloc)
CTL_PROTO(opt_tcache)
CTL_PROTO(opt_tcache_max)
CTL_PROTO(opt_tcache_gc_incr_bytes)
CTL_PROTO(opt_timer_scale)
CTL_PROTO(opt_thp)
CTL_PROTO(opt_lg_extent_max_active_fit)
CTL_PROTO(opt_prof)
CTL_PROTO(opt_prof_prefix)
CTL_PROTO(opt_prof_active)
CTL_PROTO(opt_prof_thread_active_init)
CTL_PROTO(opt_prof_bt_max)
CTL_PROTO(opt_lg_prof_sample)
CTL_PROTO(opt_lg_prof_interval)
CTL_PROTO(opt_prof_gdump)
CTL_PROTO(opt_prof_final)
CTL_PROTO(opt_prof_leak)
CTL_PROTO(opt_prof_leak_error)
CTL_PROTO(opt_prof_accum)
CTL_PROTO(opt_prof_pid_namespace)
CTL_PROTO(opt_prof_recent_alloc_max)
CTL_PROTO(opt_prof_stats)
CTL_PROTO(opt_prof_sys_thread_name)
CTL_PROTO(opt_prof_time_res)
CTL_PROTO(opt_lg_san_uaf_align)
CTL_PROTO(opt_zero_realloc)
CTL_PROTO(opt_disable_large_size_classes)
CTL_PROTO(opt_process_madvise_max_batch)
CTL_PROTO(opt_malloc_conf_symlink)
CTL_PROTO(opt_malloc_conf_env_var)
CTL_PROTO(opt_malloc_conf_global_var)
CTL_PROTO(tcache_create)
CTL_PROTO(tcache_flush)
CTL_PROTO(tcache_destroy)
CTL_PROTO(arena_i_initialized)
CTL_PROTO(arena_i_decay)
CTL_PROTO(arena_i_purge)
CTL_PROTO(arena_i_reset)
CTL_PROTO(arena_i_destroy)
CTL_PROTO(arena_i_dss)
CTL_PROTO(arena_i_oversize_threshold)
CTL_PROTO(arena_i_dirty_decay_ms)
CTL_PROTO(arena_i_muzzy_decay_ms)
CTL_PROTO(arena_i_extent_hooks)
CTL_PROTO(arena_i_retain_grow_limit)
CTL_PROTO(arena_i_name)
INDEX_PROTO(arena_i)
CTL_PROTO(arenas_bin_i_size)
CTL_PROTO(arenas_bin_i_nregs)
CTL_PROTO(arenas_bin_i_slab_size)
CTL_PROTO(arenas_bin_i_nshards)
INDEX_PROTO(arenas_bin_i)
CTL_PROTO(arenas_lextent_i_size)
INDEX_PROTO(arenas_lextent_i)
CTL_PROTO(arenas_narenas)
CTL_PROTO(arenas_dirty_decay_ms)
CTL_PROTO(arenas_muzzy_decay_ms)
CTL_PROTO(arenas_quantum)
CTL_PROTO(arenas_page)
CTL_PROTO(arenas_hugepage)
CTL_PROTO(arenas_tcache_max)
CTL_PROTO(arenas_nbins)
CTL_PROTO(arenas_nhbins)
CTL_PROTO(arenas_nlextents)
CTL_PROTO(arenas_create)
CTL_PROTO(arenas_lookup)
CTL_PROTO(prof_thread_active_init)
CTL_PROTO(prof_active)
CTL_PROTO(prof_dump)
CTL_PROTO(prof_gdump)
CTL_PROTO(prof_prefix)
CTL_PROTO(prof_reset)
CTL_PROTO(prof_interval)
CTL_PROTO(lg_prof_sample)
CTL_PROTO(prof_log_start)
CTL_PROTO(prof_log_stop)
CTL_PROTO(prof_stats_bins_i_live)
CTL_PROTO(prof_stats_bins_i_accum)
INDEX_PROTO(prof_stats_bins_i)
CTL_PROTO(prof_stats_lextents_i_live)
CTL_PROTO(prof_stats_lextents_i_accum)
INDEX_PROTO(prof_stats_lextents_i)
CTL_PROTO(stats_arenas_i_small_allocated)
CTL_PROTO(stats_arenas_i_small_nmalloc)
CTL_PROTO(stats_arenas_i_small_ndalloc)
CTL_PROTO(stats_arenas_i_small_nrequests)
CTL_PROTO(stats_arenas_i_small_nfills)
CTL_PROTO(stats_arenas_i_small_nflushes)
CTL_PROTO(stats_arenas_i_large_allocated)
CTL_PROTO(stats_arenas_i_large_nmalloc)
CTL_PROTO(stats_arenas_i_large_ndalloc)
CTL_PROTO(stats_arenas_i_large_nrequests)
CTL_PROTO(stats_arenas_i_large_nfills)
CTL_PROTO(stats_arenas_i_large_nflushes)
CTL_PROTO(stats_arenas_i_bins_j_nmalloc)
CTL_PROTO(stats_arenas_i_bins_j_ndalloc)
CTL_PROTO(stats_arenas_i_bins_j_nrequests)
CTL_PROTO(stats_arenas_i_bins_j_curregs)
CTL_PROTO(stats_arenas_i_bins_j_nfills)
CTL_PROTO(stats_arenas_i_bins_j_nflushes)
CTL_PROTO(stats_arenas_i_bins_j_nslabs)
CTL_PROTO(stats_arenas_i_bins_j_nreslabs)
CTL_PROTO(stats_arenas_i_bins_j_curslabs)
CTL_PROTO(stats_arenas_i_bins_j_nonfull_slabs)
INDEX_PROTO(stats_arenas_i_bins_j)
CTL_PROTO(stats_arenas_i_lextents_j_nmalloc)
CTL_PROTO(stats_arenas_i_lextents_j_ndalloc)
CTL_PROTO(stats_arenas_i_lextents_j_nrequests)
CTL_PROTO(stats_arenas_i_lextents_j_curlextents)
INDEX_PROTO(stats_arenas_i_lextents_j)
CTL_PROTO(stats_arenas_i_extents_j_ndirty)
CTL_PROTO(stats_arenas_i_extents_j_nmuzzy)
CTL_PROTO(stats_arenas_i_extents_j_nretained)
CTL_PROTO(stats_arenas_i_extents_j_npinned)
CTL_PROTO(stats_arenas_i_extents_j_dirty_bytes)
CTL_PROTO(stats_arenas_i_extents_j_muzzy_bytes)
CTL_PROTO(stats_arenas_i_extents_j_retained_bytes)
CTL_PROTO(stats_arenas_i_extents_j_pinned_bytes)
INDEX_PROTO(stats_arenas_i_extents_j)

/* Merged set of stats for HPA shard. */
CTL_PROTO(stats_arenas_i_hpa_shard_npageslabs)
CTL_PROTO(stats_arenas_i_hpa_shard_nactive)
CTL_PROTO(stats_arenas_i_hpa_shard_ndirty)

CTL_PROTO(stats_arenas_i_hpa_shard_npurge_passes)
CTL_PROTO(stats_arenas_i_hpa_shard_npurges)
CTL_PROTO(stats_arenas_i_hpa_shard_nhugifies)
CTL_PROTO(stats_arenas_i_hpa_shard_nhugify_failures)
CTL_PROTO(stats_arenas_i_hpa_shard_ndehugifies)

/* Set of stats for non-hugified and hugified slabs. */
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_npageslabs_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_npageslabs_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_nactive_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_nactive_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_ndirty_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_slabs_ndirty_huge)

/* A parallel set of stats for full slabs. */
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_npageslabs_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_npageslabs_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_nactive_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_nactive_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_ndirty_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_full_slabs_ndirty_huge)

/* A parallel set for the empty slabs. */
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_npageslabs_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_npageslabs_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_nactive_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_nactive_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_ndirty_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_empty_slabs_ndirty_huge)

/*
 * And one for the slabs that are neither empty nor full, but indexed by how
 * full they are.
 */
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_huge)
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_nonhuge)
CTL_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_huge)

INDEX_PROTO(stats_arenas_i_hpa_shard_nonfull_slabs_j)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_min_extents)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_max_extents)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_extents)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_ps)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_pages_per_ps)
CTL_PROTO(stats_arenas_i_hpa_shard_alloc_j_extents_per_ps)
INDEX_PROTO(stats_arenas_i_hpa_shard_alloc_j)

/*
 * The global HPA shard sets: stats.hpa_shard_sets.<i> for a set's shards added
 * up, and stats.hpa_shard_sets.<i>.shards.<j> for one of them.  Both repeat the
 * HPA leaves of an arena, hpa_sec_*, hpa_shard.* and (with the other mutexes
 * below) the HPA shard's mutexes, so their leaves are generated from one list.
 */
#define CTL_HPA_SLABS_PROTO_GEN(n)                                             \
	CTL_PROTO(n##_npageslabs_nonhuge)                                      \
	CTL_PROTO(n##_npageslabs_huge)                                         \
	CTL_PROTO(n##_nactive_nonhuge)                                         \
	CTL_PROTO(n##_nactive_huge)                                            \
	CTL_PROTO(n##_ndirty_nonhuge)                                          \
	CTL_PROTO(n##_ndirty_huge)

#define CTL_HPA_PROTO_GEN(n)                                                   \
	CTL_PROTO(stats_##n##_hpa_sec_bytes)                                   \
	CTL_PROTO(stats_##n##_hpa_sec_hits)                                    \
	CTL_PROTO(stats_##n##_hpa_sec_misses)                                  \
	CTL_PROTO(stats_##n##_hpa_sec_dalloc_flush)                            \
	CTL_PROTO(stats_##n##_hpa_sec_dalloc_noflush)                          \
	CTL_PROTO(stats_##n##_hpa_sec_overfills)                               \
	CTL_PROTO(stats_##n##_hpa_shard_npageslabs)                            \
	CTL_PROTO(stats_##n##_hpa_shard_nactive)                               \
	CTL_PROTO(stats_##n##_hpa_shard_ndirty)                                \
	CTL_PROTO(stats_##n##_hpa_shard_npurge_passes)                         \
	CTL_PROTO(stats_##n##_hpa_shard_npurges)                               \
	CTL_PROTO(stats_##n##_hpa_shard_nhugifies)                             \
	CTL_PROTO(stats_##n##_hpa_shard_nhugify_failures)                      \
	CTL_PROTO(stats_##n##_hpa_shard_ndehugifies)                           \
	CTL_HPA_SLABS_PROTO_GEN(stats_##n##_hpa_shard_slabs)                   \
	CTL_HPA_SLABS_PROTO_GEN(stats_##n##_hpa_shard_full_slabs)              \
	CTL_HPA_SLABS_PROTO_GEN(stats_##n##_hpa_shard_empty_slabs)             \
	CTL_HPA_SLABS_PROTO_GEN(stats_##n##_hpa_shard_nonfull_slabs_j)         \
	INDEX_PROTO(stats_##n##_hpa_shard_nonfull_slabs_j)                     \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_min_extents)                   \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_max_extents)                   \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_extents)                       \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_ps)                            \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_pages_per_ps)                  \
	CTL_PROTO(stats_##n##_hpa_shard_alloc_j_extents_per_ps)                \
	INDEX_PROTO(stats_##n##_hpa_shard_alloc_j)

CTL_PROTO(stats_nhpa_shard_sets)
CTL_PROTO(stats_hpa_shard_sets_i_size_max)
CTL_PROTO(stats_hpa_shard_sets_i_nshards)
CTL_HPA_PROTO_GEN(hpa_shard_sets_i)
CTL_PROTO(stats_hpa_shard_sets_i_shards_j_initialized)
CTL_HPA_PROTO_GEN(hpa_shard_sets_i_shards_j)
INDEX_PROTO(stats_hpa_shard_sets_i_shards_j)
INDEX_PROTO(stats_hpa_shard_sets_i)
#undef CTL_HPA_PROTO_GEN
#undef CTL_HPA_SLABS_PROTO_GEN

CTL_PROTO(stats_arenas_i_nthreads)
CTL_PROTO(stats_arenas_i_uptime)
CTL_PROTO(stats_arenas_i_dss)
CTL_PROTO(stats_arenas_i_dirty_decay_ms)
CTL_PROTO(stats_arenas_i_muzzy_decay_ms)
CTL_PROTO(stats_arenas_i_pactive)
CTL_PROTO(stats_arenas_i_pdirty)
CTL_PROTO(stats_arenas_i_pmuzzy)
CTL_PROTO(stats_arenas_i_mapped)
CTL_PROTO(stats_arenas_i_retained)
CTL_PROTO(stats_arenas_i_pinned)
CTL_PROTO(stats_arenas_i_extent_avail)
CTL_PROTO(stats_arenas_i_dirty_npurge)
CTL_PROTO(stats_arenas_i_dirty_nmadvise)
CTL_PROTO(stats_arenas_i_dirty_purged)
CTL_PROTO(stats_arenas_i_muzzy_npurge)
CTL_PROTO(stats_arenas_i_muzzy_nmadvise)
CTL_PROTO(stats_arenas_i_muzzy_purged)
CTL_PROTO(stats_arenas_i_base)
CTL_PROTO(stats_arenas_i_internal)
CTL_PROTO(stats_arenas_i_metadata_edata)
CTL_PROTO(stats_arenas_i_metadata_rtree)
CTL_PROTO(stats_arenas_i_metadata_thp)
CTL_PROTO(stats_arenas_i_tcache_bytes)
CTL_PROTO(stats_arenas_i_tcache_stashed_bytes)
CTL_PROTO(stats_arenas_i_resident)
CTL_PROTO(stats_arenas_i_abandoned_vm)
CTL_PROTO(stats_arenas_i_hpa_sec_bytes)
CTL_PROTO(stats_arenas_i_hpa_sec_hits)
CTL_PROTO(stats_arenas_i_hpa_sec_misses)
CTL_PROTO(stats_arenas_i_hpa_sec_dalloc_flush)
CTL_PROTO(stats_arenas_i_hpa_sec_dalloc_noflush)
CTL_PROTO(stats_arenas_i_hpa_sec_overfills)
CTL_PROTO(stats_arenas_i_pac_sec_bytes)
CTL_PROTO(stats_arenas_i_pac_sec_hits)
CTL_PROTO(stats_arenas_i_pac_sec_misses)
CTL_PROTO(stats_arenas_i_pac_sec_dalloc_flush)
CTL_PROTO(stats_arenas_i_pac_sec_dalloc_noflush)
INDEX_PROTO(stats_arenas_i)
CTL_PROTO(stats_allocated)
CTL_PROTO(stats_active)
CTL_PROTO(stats_background_thread_num_threads)
CTL_PROTO(stats_background_thread_num_runs)
CTL_PROTO(stats_background_thread_run_interval)
CTL_PROTO(stats_metadata)
CTL_PROTO(stats_metadata_edata)
CTL_PROTO(stats_metadata_rtree)
CTL_PROTO(stats_metadata_thp)
CTL_PROTO(stats_resident)
CTL_PROTO(stats_mapped)
CTL_PROTO(stats_retained)
CTL_PROTO(stats_pinned)
CTL_PROTO(stats_zero_reallocs)
CTL_PROTO(approximate_stats_active)
CTL_PROTO(experimental_hooks_prof_backtrace)
CTL_PROTO(experimental_hooks_prof_dump)
CTL_PROTO(experimental_hooks_prof_sample)
CTL_PROTO(experimental_hooks_prof_sample_free)
CTL_PROTO(experimental_hooks_thread_event)
CTL_PROTO(experimental_utilization_batch_query)
CTL_PROTO(experimental_prof_recent_alloc_max)
CTL_PROTO(experimental_prof_recent_alloc_dump)
CTL_PROTO(experimental_arenas_create_ext)
CTL_PROTO(experimental_prof_nmissed)
CTL_PROTO(experimental_prof_bytes_missed)

#define MUTEX_STATS_CTL_PROTO_GEN(n)                                           \
	CTL_PROTO(stats_##n##_num_ops)                                         \
	CTL_PROTO(stats_##n##_num_wait)                                        \
	CTL_PROTO(stats_##n##_num_spin_acq)                                    \
	CTL_PROTO(stats_##n##_num_owner_switch)                                \
	CTL_PROTO(stats_##n##_total_wait_time)                                 \
	CTL_PROTO(stats_##n##_max_wait_time)                                   \
	CTL_PROTO(stats_##n##_max_num_thds)

/* Global mutexes. */
#define OP(mtx) MUTEX_STATS_CTL_PROTO_GEN(mutexes_##mtx)
MUTEX_PROF_GLOBAL_MUTEXES
#undef OP

/* Per arena mutexes. */
#define OP(mtx) MUTEX_STATS_CTL_PROTO_GEN(arenas_i_mutexes_##mtx)
MUTEX_PROF_ARENA_MUTEXES
#undef OP

/* Arena bin mutexes. */
MUTEX_STATS_CTL_PROTO_GEN(arenas_i_bins_j_mutex)

/* HPA shard set and shard mutexes. */
#define OP(mtx) MUTEX_STATS_CTL_PROTO_GEN(hpa_shard_sets_i_mutexes_##mtx)
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
#define OP(mtx)                                                                \
	MUTEX_STATS_CTL_PROTO_GEN(hpa_shard_sets_i_shards_j_mutexes_##mtx)
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
#undef MUTEX_STATS_CTL_PROTO_GEN

CTL_PROTO(stats_mutexes_reset)

/******************************************************************************/
/* mallctl tree. */

#define NAME(n) {true}, n
#define CHILD(t, c)                                                            \
	sizeof(c##_node) / sizeof(ctl_##t##_node_t), (ctl_node_t *)c##_node,   \
	    NULL
#define CTL(c) 0, NULL, c##_ctl

/*
 * Only handles internal indexed nodes, since there are currently no external
 * ones.
 */
#define INDEX(i) {false}, i##_index

static const ctl_named_node_t thread_tcache_ncached_max_node[] = {
    {NAME("read_sizeclass"), CTL(thread_tcache_ncached_max_read_sizeclass)},
    {NAME("write"), CTL(thread_tcache_ncached_max_write)}};

static const ctl_named_node_t thread_tcache_node[] = {
    {NAME("enabled"), CTL(thread_tcache_enabled)},
    {NAME("max"), CTL(thread_tcache_max)},
    {NAME("flush"), CTL(thread_tcache_flush)},
    {NAME("ncached_max"), CHILD(named, thread_tcache_ncached_max)}};

static const ctl_named_node_t thread_peak_node[] = {
    {NAME("read"), CTL(thread_peak_read)},
    {NAME("reset"), CTL(thread_peak_reset)},
};

static const ctl_named_node_t thread_prof_node[] = {
    {NAME("name"), CTL(thread_prof_name)},
    {NAME("active"), CTL(thread_prof_active)}};

static const ctl_named_node_t thread_node[] = {
    {NAME("arena"), CTL(thread_arena)},
    {NAME("allocated"), CTL(thread_allocated)},
    {NAME("allocatedp"), CTL(thread_allocatedp)},
    {NAME("deallocated"), CTL(thread_deallocated)},
    {NAME("deallocatedp"), CTL(thread_deallocatedp)},
    {NAME("tcache"), CHILD(named, thread_tcache)},
    {NAME("peak"), CHILD(named, thread_peak)},
    {NAME("prof"), CHILD(named, thread_prof)},
    {NAME("idle"), CTL(thread_idle)}};

static const ctl_named_node_t config_node[] = {
    {NAME("cache_oblivious"), CTL(config_cache_oblivious)},
    {NAME("debug"), CTL(config_debug)}, {NAME("fill"), CTL(config_fill)},
    {NAME("infallible_new"), CTL(config_infallible_new)},
    {NAME("lazy_lock"), CTL(config_lazy_lock)},
    {NAME("malloc_conf"), CTL(config_malloc_conf)},
    {NAME("opt_safety_checks"), CTL(config_opt_safety_checks)},
    {NAME("prof"), CTL(config_prof)},
    {NAME("prof_libgcc"), CTL(config_prof_libgcc)},
    {NAME("prof_libunwind"), CTL(config_prof_libunwind)},
    {NAME("stats"), CTL(config_stats)}, {NAME("utrace"), CTL(config_utrace)},
    {NAME("xmalloc"), CTL(config_xmalloc)}};

static const ctl_named_node_t opt_malloc_conf_node[] = {
    {NAME("symlink"), CTL(opt_malloc_conf_symlink)},
    {NAME("env_var"), CTL(opt_malloc_conf_env_var)},
    {NAME("global_var"), CTL(opt_malloc_conf_global_var)}};

static const ctl_named_node_t opt_node[] = {{NAME("abort"), CTL(opt_abort)},
    {NAME("abort_conf"), CTL(opt_abort_conf)},
#ifdef DYNAMIC_PAGE_SIZE
    {NAME("lg_page"), CTL(opt_lg_page)},
#endif /* DYNAMIC_PAGE_SIZE */
    {NAME("cache_oblivious"), CTL(opt_cache_oblivious)},
    {NAME("trust_madvise"), CTL(opt_trust_madvise)},
    {NAME("experimental_hpa_start_huge_if_thp_always"),
        CTL(opt_experimental_hpa_start_huge_if_thp_always)},
    {NAME("experimental_hpa_enforce_hugify"),
        CTL(opt_experimental_hpa_enforce_hugify)},
    {NAME("experimental_hpa_sec_trim"), CTL(opt_experimental_hpa_sec_trim)},
    {NAME("confirm_conf"), CTL(opt_confirm_conf)}, {NAME("hpa"), CTL(opt_hpa)},
    {NAME("hpa_slab_max_alloc"), CTL(opt_hpa_slab_max_alloc)},
    {NAME("hpa_hugification_threshold"), CTL(opt_hpa_hugification_threshold)},
    {NAME("hpa_hugify_delay_ms"), CTL(opt_hpa_hugify_delay_ms)},
    {NAME("hpa_hugify_sync"), CTL(opt_hpa_hugify_sync)},
    {NAME("hpa_min_purge_interval_ms"), CTL(opt_hpa_min_purge_interval_ms)},
    {NAME("hpa_purge_threshold"), CTL(opt_hpa_purge_threshold)},
    {NAME("hpa_hugify_style"), CTL(opt_hpa_hugify_style)},
    {NAME("hpa_dirty_mult"), CTL(opt_hpa_dirty_mult)},
    {NAME("hpa_sec_nshards"), CTL(opt_hpa_sec_nshards)},
    {NAME("hpa_sec_max_alloc"), CTL(opt_hpa_sec_max_alloc)},
    {NAME("hpa_sec_max_bytes"), CTL(opt_hpa_sec_max_bytes)},
    {NAME("hpa_shard_sets"), CTL(opt_hpa_shard_sets)},
    {NAME("experimental_pac_sec_nshards"),
        CTL(opt_experimental_pac_sec_nshards)},
    {NAME("experimental_pac_sec_max_alloc"),
        CTL(opt_experimental_pac_sec_max_alloc)},
    {NAME("experimental_pac_sec_max_bytes"),
        CTL(opt_experimental_pac_sec_max_bytes)},
    {NAME("huge_arena_pac_thp"), CTL(opt_huge_arena_pac_thp)},
    {NAME("metadata_thp"), CTL(opt_metadata_thp)},
    {NAME("retain"), CTL(opt_retain)}, {NAME("dss"), CTL(opt_dss)},
    {NAME("narenas"), CTL(opt_narenas)},
    {NAME("percpu_arena"), CTL(opt_percpu_arena)},
    {NAME("oversize_threshold"), CTL(opt_oversize_threshold)},
    {NAME("mutex_max_spin"), CTL(opt_mutex_max_spin)},
    {NAME("background_thread"), CTL(opt_background_thread)},
    {NAME("max_background_threads"), CTL(opt_max_background_threads)},
    {NAME("dirty_decay_ms"), CTL(opt_dirty_decay_ms)},
    {NAME("muzzy_decay_ms"), CTL(opt_muzzy_decay_ms)},
    {NAME("stats_print"), CTL(opt_stats_print)},
    {NAME("stats_print_opts"), CTL(opt_stats_print_opts)},
    {NAME("stats_interval"), CTL(opt_stats_interval)},
    {NAME("stats_interval_opts"), CTL(opt_stats_interval_opts)},
    {NAME("junk"), CTL(opt_junk)}, {NAME("zero"), CTL(opt_zero)},
    {NAME("utrace"), CTL(opt_utrace)}, {NAME("xmalloc"), CTL(opt_xmalloc)},
    {NAME("tcache"), CTL(opt_tcache)},
    {NAME("tcache_max"), CTL(opt_tcache_max)},
    {NAME("tcache_gc_incr_bytes"), CTL(opt_tcache_gc_incr_bytes)},
    {NAME("timer_scale"), CTL(opt_timer_scale)},
    {NAME("thp"), CTL(opt_thp)},
    {NAME("lg_extent_max_active_fit"), CTL(opt_lg_extent_max_active_fit)},
    {NAME("prof"), CTL(opt_prof)}, {NAME("prof_prefix"), CTL(opt_prof_prefix)},
    {NAME("prof_active"), CTL(opt_prof_active)},
    {NAME("prof_thread_active_init"), CTL(opt_prof_thread_active_init)},
    {NAME("prof_bt_max"), CTL(opt_prof_bt_max)},
    {NAME("lg_prof_sample"), CTL(opt_lg_prof_sample)},
    {NAME("lg_prof_interval"), CTL(opt_lg_prof_interval)},
    {NAME("prof_gdump"), CTL(opt_prof_gdump)},
    {NAME("prof_final"), CTL(opt_prof_final)},
    {NAME("prof_leak"), CTL(opt_prof_leak)},
    {NAME("prof_leak_error"), CTL(opt_prof_leak_error)},
    {NAME("prof_accum"), CTL(opt_prof_accum)},
    {NAME("prof_pid_namespace"), CTL(opt_prof_pid_namespace)},
    {NAME("prof_recent_alloc_max"), CTL(opt_prof_recent_alloc_max)},
    {NAME("prof_stats"), CTL(opt_prof_stats)},
    {NAME("prof_sys_thread_name"), CTL(opt_prof_sys_thread_name)},
    {NAME("prof_time_resolution"), CTL(opt_prof_time_res)},
    {NAME("lg_san_uaf_align"), CTL(opt_lg_san_uaf_align)},
    {NAME("zero_realloc"), CTL(opt_zero_realloc)},
    {NAME("debug_double_free_max_scan"), CTL(opt_debug_double_free_max_scan)},
    {NAME("disable_large_size_classes"), CTL(opt_disable_large_size_classes)},
    {NAME("process_madvise_max_batch"), CTL(opt_process_madvise_max_batch)},
    {NAME("malloc_conf"), CHILD(named, opt_malloc_conf)}};

static const ctl_named_node_t tcache_node[] = {
    {NAME("create"), CTL(tcache_create)}, {NAME("flush"), CTL(tcache_flush)},
    {NAME("destroy"), CTL(tcache_destroy)}};

static const ctl_named_node_t arena_i_node[] = {
    {NAME("initialized"), CTL(arena_i_initialized)},
    {NAME("decay"), CTL(arena_i_decay)}, {NAME("purge"), CTL(arena_i_purge)},
    {NAME("reset"), CTL(arena_i_reset)},
    {NAME("destroy"), CTL(arena_i_destroy)}, {NAME("dss"), CTL(arena_i_dss)},
    /*
	 * Undocumented for now, since we anticipate an arena API in flux after
	 * we cut the last 5-series release.
	 */
    {NAME("oversize_threshold"), CTL(arena_i_oversize_threshold)},
    {NAME("dirty_decay_ms"), CTL(arena_i_dirty_decay_ms)},
    {NAME("muzzy_decay_ms"), CTL(arena_i_muzzy_decay_ms)},
    {NAME("extent_hooks"), CTL(arena_i_extent_hooks)},
    {NAME("retain_grow_limit"), CTL(arena_i_retain_grow_limit)},
    {NAME("name"), CTL(arena_i_name)}};
static const ctl_named_node_t super_arena_i_node[] = {
    {NAME(""), CHILD(named, arena_i)}};

static const ctl_indexed_node_t arena_node[] = {{INDEX(arena_i)}};

static const ctl_named_node_t arenas_bin_i_node[] = {
    {NAME("size"), CTL(arenas_bin_i_size)},
    {NAME("nregs"), CTL(arenas_bin_i_nregs)},
    {NAME("slab_size"), CTL(arenas_bin_i_slab_size)},
    {NAME("nshards"), CTL(arenas_bin_i_nshards)}};
static const ctl_named_node_t super_arenas_bin_i_node[] = {
    {NAME(""), CHILD(named, arenas_bin_i)}};

static const ctl_indexed_node_t arenas_bin_node[] = {{INDEX(arenas_bin_i)}};

static const ctl_named_node_t arenas_lextent_i_node[] = {
    {NAME("size"), CTL(arenas_lextent_i_size)}};
static const ctl_named_node_t super_arenas_lextent_i_node[] = {
    {NAME(""), CHILD(named, arenas_lextent_i)}};

static const ctl_indexed_node_t arenas_lextent_node[] = {
    {INDEX(arenas_lextent_i)}};

static const ctl_named_node_t arenas_node[] = {
    {NAME("narenas"), CTL(arenas_narenas)},
    {NAME("dirty_decay_ms"), CTL(arenas_dirty_decay_ms)},
    {NAME("muzzy_decay_ms"), CTL(arenas_muzzy_decay_ms)},
    {NAME("quantum"), CTL(arenas_quantum)}, {NAME("page"), CTL(arenas_page)},
    {NAME("hugepage"), CTL(arenas_hugepage)},
    {NAME("tcache_max"), CTL(arenas_tcache_max)},
    {NAME("nbins"), CTL(arenas_nbins)}, {NAME("nhbins"), CTL(arenas_nhbins)},
    {NAME("bin"), CHILD(indexed, arenas_bin)},
    {NAME("nlextents"), CTL(arenas_nlextents)},
    {NAME("lextent"), CHILD(indexed, arenas_lextent)},
    {NAME("create"), CTL(arenas_create)}, {NAME("lookup"), CTL(arenas_lookup)}};

static const ctl_named_node_t prof_stats_bins_i_node[] = {
    {NAME("live"), CTL(prof_stats_bins_i_live)},
    {NAME("accum"), CTL(prof_stats_bins_i_accum)}};

static const ctl_named_node_t super_prof_stats_bins_i_node[] = {
    {NAME(""), CHILD(named, prof_stats_bins_i)}};

static const ctl_indexed_node_t prof_stats_bins_node[] = {
    {INDEX(prof_stats_bins_i)}};

static const ctl_named_node_t prof_stats_lextents_i_node[] = {
    {NAME("live"), CTL(prof_stats_lextents_i_live)},
    {NAME("accum"), CTL(prof_stats_lextents_i_accum)}};

static const ctl_named_node_t super_prof_stats_lextents_i_node[] = {
    {NAME(""), CHILD(named, prof_stats_lextents_i)}};

static const ctl_indexed_node_t prof_stats_lextents_node[] = {
    {INDEX(prof_stats_lextents_i)}};

static const ctl_named_node_t prof_stats_node[] = {
    {NAME("bins"), CHILD(indexed, prof_stats_bins)},
    {NAME("lextents"), CHILD(indexed, prof_stats_lextents)},
};

static const ctl_named_node_t prof_node[] = {
    {NAME("thread_active_init"), CTL(prof_thread_active_init)},
    {NAME("active"), CTL(prof_active)}, {NAME("dump"), CTL(prof_dump)},
    {NAME("gdump"), CTL(prof_gdump)}, {NAME("prefix"), CTL(prof_prefix)},
    {NAME("reset"), CTL(prof_reset)}, {NAME("interval"), CTL(prof_interval)},
    {NAME("lg_sample"), CTL(lg_prof_sample)},
    {NAME("log_start"), CTL(prof_log_start)},
    {NAME("log_stop"), CTL(prof_log_stop)},
    {NAME("stats"), CHILD(named, prof_stats)}};

static const ctl_named_node_t stats_arenas_i_small_node[] = {
    {NAME("allocated"), CTL(stats_arenas_i_small_allocated)},
    {NAME("nmalloc"), CTL(stats_arenas_i_small_nmalloc)},
    {NAME("ndalloc"), CTL(stats_arenas_i_small_ndalloc)},
    {NAME("nrequests"), CTL(stats_arenas_i_small_nrequests)},
    {NAME("nfills"), CTL(stats_arenas_i_small_nfills)},
    {NAME("nflushes"), CTL(stats_arenas_i_small_nflushes)}};

static const ctl_named_node_t stats_arenas_i_large_node[] = {
    {NAME("allocated"), CTL(stats_arenas_i_large_allocated)},
    {NAME("nmalloc"), CTL(stats_arenas_i_large_nmalloc)},
    {NAME("ndalloc"), CTL(stats_arenas_i_large_ndalloc)},
    {NAME("nrequests"), CTL(stats_arenas_i_large_nrequests)},
    {NAME("nfills"), CTL(stats_arenas_i_large_nfills)},
    {NAME("nflushes"), CTL(stats_arenas_i_large_nflushes)}};

#define MUTEX_PROF_DATA_NODE(prefix)                                                                          \
	static const ctl_named_node_t stats_##prefix##_node[] = {                                             \
	    {NAME("num_ops"), CTL(stats_##prefix##_num_ops)},                                                 \
	    {NAME("num_wait"), CTL(stats_##prefix##_num_wait)},                                               \
	    {NAME("num_spin_acq"), CTL(stats_##prefix##_num_spin_acq)},                                       \
	    {NAME("num_owner_switch"),                                                                        \
	        CTL(stats_##prefix##_num_owner_switch)},                                                      \
	    {NAME("total_wait_time"), CTL(stats_##prefix##_total_wait_time)},                                 \
	    {NAME("max_wait_time"), CTL(stats_##prefix##_max_wait_time)},                                     \
	    {NAME("max_num_thds"),                                                                            \
	        CTL(stats_##prefix##_max_num_thds)} /* Note that # of current waiting thread not provided. */ \
	};

MUTEX_PROF_DATA_NODE(arenas_i_bins_j_mutex)

static const ctl_named_node_t stats_arenas_i_bins_j_node[] = {
    {NAME("nmalloc"), CTL(stats_arenas_i_bins_j_nmalloc)},
    {NAME("ndalloc"), CTL(stats_arenas_i_bins_j_ndalloc)},
    {NAME("nrequests"), CTL(stats_arenas_i_bins_j_nrequests)},
    {NAME("curregs"), CTL(stats_arenas_i_bins_j_curregs)},
    {NAME("nfills"), CTL(stats_arenas_i_bins_j_nfills)},
    {NAME("nflushes"), CTL(stats_arenas_i_bins_j_nflushes)},
    {NAME("nslabs"), CTL(stats_arenas_i_bins_j_nslabs)},
    {NAME("nreslabs"), CTL(stats_arenas_i_bins_j_nreslabs)},
    {NAME("curslabs"), CTL(stats_arenas_i_bins_j_curslabs)},
    {NAME("nonfull_slabs"), CTL(stats_arenas_i_bins_j_nonfull_slabs)},
    {NAME("mutex"), CHILD(named, stats_arenas_i_bins_j_mutex)}};

static const ctl_named_node_t super_stats_arenas_i_bins_j_node[] = {
    {NAME(""), CHILD(named, stats_arenas_i_bins_j)}};

static const ctl_indexed_node_t stats_arenas_i_bins_node[] = {
    {INDEX(stats_arenas_i_bins_j)}};

static const ctl_named_node_t stats_arenas_i_lextents_j_node[] = {
    {NAME("nmalloc"), CTL(stats_arenas_i_lextents_j_nmalloc)},
    {NAME("ndalloc"), CTL(stats_arenas_i_lextents_j_ndalloc)},
    {NAME("nrequests"), CTL(stats_arenas_i_lextents_j_nrequests)},
    {NAME("curlextents"), CTL(stats_arenas_i_lextents_j_curlextents)}};
static const ctl_named_node_t super_stats_arenas_i_lextents_j_node[] = {
    {NAME(""), CHILD(named, stats_arenas_i_lextents_j)}};

static const ctl_indexed_node_t stats_arenas_i_lextents_node[] = {
    {INDEX(stats_arenas_i_lextents_j)}};

static const ctl_named_node_t stats_arenas_i_extents_j_node[] = {
    {NAME("ndirty"), CTL(stats_arenas_i_extents_j_ndirty)},
    {NAME("nmuzzy"), CTL(stats_arenas_i_extents_j_nmuzzy)},
    {NAME("nretained"), CTL(stats_arenas_i_extents_j_nretained)},
    {NAME("npinned"), CTL(stats_arenas_i_extents_j_npinned)},
    {NAME("dirty_bytes"), CTL(stats_arenas_i_extents_j_dirty_bytes)},
    {NAME("muzzy_bytes"), CTL(stats_arenas_i_extents_j_muzzy_bytes)},
    {NAME("retained_bytes"), CTL(stats_arenas_i_extents_j_retained_bytes)},
    {NAME("pinned_bytes"), CTL(stats_arenas_i_extents_j_pinned_bytes)}};

static const ctl_named_node_t super_stats_arenas_i_extents_j_node[] = {
    {NAME(""), CHILD(named, stats_arenas_i_extents_j)}};

static const ctl_indexed_node_t stats_arenas_i_extents_node[] = {
    {INDEX(stats_arenas_i_extents_j)}};

#define OP(mtx) MUTEX_PROF_DATA_NODE(arenas_i_mutexes_##mtx)
MUTEX_PROF_ARENA_MUTEXES
#undef OP

static const ctl_named_node_t stats_arenas_i_mutexes_node[] = {
#define OP(mtx) {NAME(#mtx), CHILD(named, stats_arenas_i_mutexes_##mtx)},
    MUTEX_PROF_ARENA_MUTEXES
#undef OP
};

static const ctl_named_node_t stats_arenas_i_hpa_shard_slabs_node[] = {
    {NAME("npageslabs_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_slabs_npageslabs_nonhuge)},
    {NAME("npageslabs_huge"),
        CTL(stats_arenas_i_hpa_shard_slabs_npageslabs_huge)},
    {NAME("nactive_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_slabs_nactive_nonhuge)},
    {NAME("nactive_huge"), CTL(stats_arenas_i_hpa_shard_slabs_nactive_huge)},
    {NAME("ndirty_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_slabs_ndirty_nonhuge)},
    {NAME("ndirty_huge"), CTL(stats_arenas_i_hpa_shard_slabs_ndirty_huge)}};

static const ctl_named_node_t stats_arenas_i_hpa_shard_full_slabs_node[] = {
    {NAME("npageslabs_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_npageslabs_nonhuge)},
    {NAME("npageslabs_huge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_npageslabs_huge)},
    {NAME("nactive_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_nactive_nonhuge)},
    {NAME("nactive_huge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_nactive_huge)},
    {NAME("ndirty_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_ndirty_nonhuge)},
    {NAME("ndirty_huge"),
        CTL(stats_arenas_i_hpa_shard_full_slabs_ndirty_huge)}};

static const ctl_named_node_t stats_arenas_i_hpa_shard_empty_slabs_node[] = {
    {NAME("npageslabs_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_npageslabs_nonhuge)},
    {NAME("npageslabs_huge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_npageslabs_huge)},
    {NAME("nactive_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_nactive_nonhuge)},
    {NAME("nactive_huge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_nactive_huge)},
    {NAME("ndirty_nonhuge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_ndirty_nonhuge)},
    {NAME("ndirty_huge"),
        CTL(stats_arenas_i_hpa_shard_empty_slabs_ndirty_huge)}};

static const ctl_named_node_t stats_arenas_i_hpa_shard_nonfull_slabs_j_node[] =
    {{NAME("npageslabs_nonhuge"),
         CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_nonhuge)},
        {NAME("npageslabs_huge"),
            CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_huge)},
        {NAME("nactive_nonhuge"),
            CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_nonhuge)},
        {NAME("nactive_huge"),
            CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_huge)},
        {NAME("ndirty_nonhuge"),
            CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_nonhuge)},
        {NAME("ndirty_huge"),
            CTL(stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_huge)}};

static const ctl_named_node_t
    super_stats_arenas_i_hpa_shard_nonfull_slabs_j_node[] = {
        {NAME(""), CHILD(named, stats_arenas_i_hpa_shard_nonfull_slabs_j)}};

static const ctl_indexed_node_t stats_arenas_i_hpa_shard_nonfull_slabs_node[] =
    {{INDEX(stats_arenas_i_hpa_shard_nonfull_slabs_j)}};

static const ctl_named_node_t stats_arenas_i_hpa_shard_alloc_j_node[] = {
    {NAME("min_extents"), CTL(stats_arenas_i_hpa_shard_alloc_j_min_extents)},
    {NAME("max_extents"), CTL(stats_arenas_i_hpa_shard_alloc_j_max_extents)},
    {NAME("extents"), CTL(stats_arenas_i_hpa_shard_alloc_j_extents)},
    {NAME("ps"), CTL(stats_arenas_i_hpa_shard_alloc_j_ps)},
    {NAME("pages_per_ps"), CTL(stats_arenas_i_hpa_shard_alloc_j_pages_per_ps)},
    {NAME("extents_per_ps"),
        CTL(stats_arenas_i_hpa_shard_alloc_j_extents_per_ps)}};

static const ctl_named_node_t super_stats_arenas_i_hpa_shard_alloc_j_node[] = {
    {NAME(""), CHILD(named, stats_arenas_i_hpa_shard_alloc_j)}};

static const ctl_indexed_node_t stats_arenas_i_hpa_shard_alloc_node[] = {
    {INDEX(stats_arenas_i_hpa_shard_alloc_j)}};

static const ctl_named_node_t stats_arenas_i_hpa_shard_node[] = {
    {NAME("npageslabs"), CTL(stats_arenas_i_hpa_shard_npageslabs)},
    {NAME("nactive"), CTL(stats_arenas_i_hpa_shard_nactive)},
    {NAME("ndirty"), CTL(stats_arenas_i_hpa_shard_ndirty)},

    {NAME("slabs"), CHILD(named, stats_arenas_i_hpa_shard_slabs)},

    {NAME("npurge_passes"), CTL(stats_arenas_i_hpa_shard_npurge_passes)},
    {NAME("npurges"), CTL(stats_arenas_i_hpa_shard_npurges)},
    {NAME("nhugifies"), CTL(stats_arenas_i_hpa_shard_nhugifies)},
    {NAME("nhugify_failures"), CTL(stats_arenas_i_hpa_shard_nhugify_failures)},
    {NAME("ndehugifies"), CTL(stats_arenas_i_hpa_shard_ndehugifies)},

    {NAME("alloc"), CHILD(indexed, stats_arenas_i_hpa_shard_alloc)},

    {NAME("full_slabs"), CHILD(named, stats_arenas_i_hpa_shard_full_slabs)},
    {NAME("empty_slabs"), CHILD(named, stats_arenas_i_hpa_shard_empty_slabs)},
    {NAME("nonfull_slabs"),
        CHILD(indexed, stats_arenas_i_hpa_shard_nonfull_slabs)}};

static const ctl_named_node_t stats_arenas_i_node[] = {
    {NAME("nthreads"), CTL(stats_arenas_i_nthreads)},
    {NAME("uptime"), CTL(stats_arenas_i_uptime)},
    {NAME("dss"), CTL(stats_arenas_i_dss)},
    {NAME("dirty_decay_ms"), CTL(stats_arenas_i_dirty_decay_ms)},
    {NAME("muzzy_decay_ms"), CTL(stats_arenas_i_muzzy_decay_ms)},
    {NAME("pactive"), CTL(stats_arenas_i_pactive)},
    {NAME("pdirty"), CTL(stats_arenas_i_pdirty)},
    {NAME("pmuzzy"), CTL(stats_arenas_i_pmuzzy)},
    {NAME("mapped"), CTL(stats_arenas_i_mapped)},
    {NAME("retained"), CTL(stats_arenas_i_retained)},
    {NAME("pinned"), CTL(stats_arenas_i_pinned)},
    {NAME("extent_avail"), CTL(stats_arenas_i_extent_avail)},
    {NAME("dirty_npurge"), CTL(stats_arenas_i_dirty_npurge)},
    {NAME("dirty_nmadvise"), CTL(stats_arenas_i_dirty_nmadvise)},
    {NAME("dirty_purged"), CTL(stats_arenas_i_dirty_purged)},
    {NAME("muzzy_npurge"), CTL(stats_arenas_i_muzzy_npurge)},
    {NAME("muzzy_nmadvise"), CTL(stats_arenas_i_muzzy_nmadvise)},
    {NAME("muzzy_purged"), CTL(stats_arenas_i_muzzy_purged)},
    {NAME("base"), CTL(stats_arenas_i_base)},
    {NAME("internal"), CTL(stats_arenas_i_internal)},
    {NAME("metadata_edata"), CTL(stats_arenas_i_metadata_edata)},
    {NAME("metadata_rtree"), CTL(stats_arenas_i_metadata_rtree)},
    {NAME("metadata_thp"), CTL(stats_arenas_i_metadata_thp)},
    {NAME("tcache_bytes"), CTL(stats_arenas_i_tcache_bytes)},
    {NAME("tcache_stashed_bytes"), CTL(stats_arenas_i_tcache_stashed_bytes)},
    {NAME("resident"), CTL(stats_arenas_i_resident)},
    {NAME("abandoned_vm"), CTL(stats_arenas_i_abandoned_vm)},
    {NAME("hpa_sec_bytes"), CTL(stats_arenas_i_hpa_sec_bytes)},
    {NAME("hpa_sec_hits"), CTL(stats_arenas_i_hpa_sec_hits)},
    {NAME("hpa_sec_misses"), CTL(stats_arenas_i_hpa_sec_misses)},
    {NAME("hpa_sec_dalloc_noflush"),
        CTL(stats_arenas_i_hpa_sec_dalloc_noflush)},
    {NAME("hpa_sec_dalloc_flush"), CTL(stats_arenas_i_hpa_sec_dalloc_flush)},
    {NAME("hpa_sec_overfills"), CTL(stats_arenas_i_hpa_sec_overfills)},
    {NAME("pac_sec_bytes"), CTL(stats_arenas_i_pac_sec_bytes)},
    {NAME("pac_sec_hits"), CTL(stats_arenas_i_pac_sec_hits)},
    {NAME("pac_sec_misses"), CTL(stats_arenas_i_pac_sec_misses)},
    {NAME("pac_sec_dalloc_noflush"),
        CTL(stats_arenas_i_pac_sec_dalloc_noflush)},
    {NAME("pac_sec_dalloc_flush"), CTL(stats_arenas_i_pac_sec_dalloc_flush)},
    {NAME("small"), CHILD(named, stats_arenas_i_small)},
    {NAME("large"), CHILD(named, stats_arenas_i_large)},
    {NAME("bins"), CHILD(indexed, stats_arenas_i_bins)},
    {NAME("lextents"), CHILD(indexed, stats_arenas_i_lextents)},
    {NAME("extents"), CHILD(indexed, stats_arenas_i_extents)},
    {NAME("mutexes"), CHILD(named, stats_arenas_i_mutexes)},
    {NAME("hpa_shard"), CHILD(named, stats_arenas_i_hpa_shard)}};
static const ctl_named_node_t super_stats_arenas_i_node[] = {
    {NAME(""), CHILD(named, stats_arenas_i)}};

static const ctl_indexed_node_t stats_arenas_node[] = {{INDEX(stats_arenas_i)}};

#define CTL_HPA_SLABS_NODE_GEN(n)                                              \
	static const ctl_named_node_t n##_node[] = {                           \
	    {NAME("npageslabs_nonhuge"), CTL(n##_npageslabs_nonhuge)},         \
	    {NAME("npageslabs_huge"), CTL(n##_npageslabs_huge)},               \
	    {NAME("nactive_nonhuge"), CTL(n##_nactive_nonhuge)},               \
	    {NAME("nactive_huge"), CTL(n##_nactive_huge)},                     \
	    {NAME("ndirty_nonhuge"), CTL(n##_ndirty_nonhuge)},                 \
	    {NAME("ndirty_huge"), CTL(n##_ndirty_huge)}};

/* The hpa_shard subtree under n, laid out as under stats.arenas.<i>. */
#define CTL_HPA_SHARD_NODE_GEN(n)                                              \
	CTL_HPA_SLABS_NODE_GEN(stats_##n##_hpa_shard_slabs)                    \
	CTL_HPA_SLABS_NODE_GEN(stats_##n##_hpa_shard_full_slabs)               \
	CTL_HPA_SLABS_NODE_GEN(stats_##n##_hpa_shard_empty_slabs)              \
	CTL_HPA_SLABS_NODE_GEN(stats_##n##_hpa_shard_nonfull_slabs_j)          \
	static const ctl_named_node_t                                          \
	    super_stats_##n##_hpa_shard_nonfull_slabs_j_node[] = {{NAME(""),   \
	        CHILD(named, stats_##n##_hpa_shard_nonfull_slabs_j)}};         \
	static const ctl_indexed_node_t                                        \
	    stats_##n##_hpa_shard_nonfull_slabs_node[] = {                     \
	        {INDEX(stats_##n##_hpa_shard_nonfull_slabs_j)}};               \
	static const ctl_named_node_t stats_##n##_hpa_shard_alloc_j_node[] = { \
	    {NAME("min_extents"),                                              \
	        CTL(stats_##n##_hpa_shard_alloc_j_min_extents)},               \
	    {NAME("max_extents"),                                              \
	        CTL(stats_##n##_hpa_shard_alloc_j_max_extents)},               \
	    {NAME("extents"), CTL(stats_##n##_hpa_shard_alloc_j_extents)},     \
	    {NAME("ps"), CTL(stats_##n##_hpa_shard_alloc_j_ps)},               \
	    {NAME("pages_per_ps"),                                             \
	        CTL(stats_##n##_hpa_shard_alloc_j_pages_per_ps)},              \
	    {NAME("extents_per_ps"),                                           \
	        CTL(stats_##n##_hpa_shard_alloc_j_extents_per_ps)}};           \
	static const ctl_named_node_t                                          \
	    super_stats_##n##_hpa_shard_alloc_j_node[] = {                     \
	        {NAME(""), CHILD(named, stats_##n##_hpa_shard_alloc_j)}};      \
	static const ctl_indexed_node_t stats_##n##_hpa_shard_alloc_node[] = { \
	    {INDEX(stats_##n##_hpa_shard_alloc_j)}};                           \
	static const ctl_named_node_t stats_##n##_hpa_shard_node[] = {         \
	    {NAME("npageslabs"), CTL(stats_##n##_hpa_shard_npageslabs)},       \
	    {NAME("nactive"), CTL(stats_##n##_hpa_shard_nactive)},             \
	    {NAME("ndirty"), CTL(stats_##n##_hpa_shard_ndirty)},               \
	    {NAME("slabs"), CHILD(named, stats_##n##_hpa_shard_slabs)},        \
	    {NAME("npurge_passes"), CTL(stats_##n##_hpa_shard_npurge_passes)}, \
	    {NAME("npurges"), CTL(stats_##n##_hpa_shard_npurges)},             \
	    {NAME("nhugifies"), CTL(stats_##n##_hpa_shard_nhugifies)},         \
	    {NAME("nhugify_failures"),                                         \
	        CTL(stats_##n##_hpa_shard_nhugify_failures)},                  \
	    {NAME("ndehugifies"), CTL(stats_##n##_hpa_shard_ndehugifies)},     \
	    {NAME("alloc"), CHILD(indexed, stats_##n##_hpa_shard_alloc)},      \
	    {NAME("full_slabs"),                                               \
	        CHILD(named, stats_##n##_hpa_shard_full_slabs)},               \
	    {NAME("empty_slabs"),                                              \
	        CHILD(named, stats_##n##_hpa_shard_empty_slabs)},              \
	    {NAME("nonfull_slabs"),                                            \
	        CHILD(indexed, stats_##n##_hpa_shard_nonfull_slabs)}};

/*
 * The entries of n's node that an arena's node has too: hpa_sec_*, hpa_shard
 * and mutexes, which here has only the HPA shard's mutexes.
 */
#define CTL_HPA_NODES(n)                                                       \
	{NAME("hpa_sec_bytes"), CTL(stats_##n##_hpa_sec_bytes)},               \
	    {NAME("hpa_sec_hits"), CTL(stats_##n##_hpa_sec_hits)},             \
	    {NAME("hpa_sec_misses"), CTL(stats_##n##_hpa_sec_misses)},         \
	    {NAME("hpa_sec_dalloc_noflush"),                                   \
	        CTL(stats_##n##_hpa_sec_dalloc_noflush)},                      \
	    {NAME("hpa_sec_dalloc_flush"),                                     \
	        CTL(stats_##n##_hpa_sec_dalloc_flush)},                        \
	    {NAME("hpa_sec_overfills"), CTL(stats_##n##_hpa_sec_overfills)},   \
	    {NAME("hpa_shard"), CHILD(named, stats_##n##_hpa_shard)},          \
	    {NAME("mutexes"), CHILD(named, stats_##n##_mutexes)}

#define OP(mtx) MUTEX_PROF_DATA_NODE(hpa_shard_sets_i_shards_j_mutexes_##mtx)
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP

static const ctl_named_node_t stats_hpa_shard_sets_i_shards_j_mutexes_node[] = {
#define OP(mtx)                                                                \
	{NAME(#mtx),                                                           \
	    CHILD(named, stats_hpa_shard_sets_i_shards_j_mutexes_##mtx)},
    MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
};

CTL_HPA_SHARD_NODE_GEN(hpa_shard_sets_i_shards_j)

static const ctl_named_node_t stats_hpa_shard_sets_i_shards_j_node[] = {
    {NAME("initialized"), CTL(stats_hpa_shard_sets_i_shards_j_initialized)},
    CTL_HPA_NODES(hpa_shard_sets_i_shards_j)};
static const ctl_named_node_t super_stats_hpa_shard_sets_i_shards_j_node[] = {
    {NAME(""), CHILD(named, stats_hpa_shard_sets_i_shards_j)}};

static const ctl_indexed_node_t stats_hpa_shard_sets_i_shards_node[] = {
    {INDEX(stats_hpa_shard_sets_i_shards_j)}};

#define OP(mtx) MUTEX_PROF_DATA_NODE(hpa_shard_sets_i_mutexes_##mtx)
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP

static const ctl_named_node_t stats_hpa_shard_sets_i_mutexes_node[] = {
#define OP(mtx)                                                                \
	{NAME(#mtx), CHILD(named, stats_hpa_shard_sets_i_mutexes_##mtx)},
    MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
};

CTL_HPA_SHARD_NODE_GEN(hpa_shard_sets_i)

static const ctl_named_node_t stats_hpa_shard_sets_i_node[] = {
    {NAME("size_max"), CTL(stats_hpa_shard_sets_i_size_max)},
    {NAME("nshards"), CTL(stats_hpa_shard_sets_i_nshards)},
    CTL_HPA_NODES(hpa_shard_sets_i),
    {NAME("shards"), CHILD(indexed, stats_hpa_shard_sets_i_shards)}};
static const ctl_named_node_t super_stats_hpa_shard_sets_i_node[] = {
    {NAME(""), CHILD(named, stats_hpa_shard_sets_i)}};

static const ctl_indexed_node_t stats_hpa_shard_sets_node[] = {
    {INDEX(stats_hpa_shard_sets_i)}};
#undef CTL_HPA_NODES
#undef CTL_HPA_SHARD_NODE_GEN
#undef CTL_HPA_SLABS_NODE_GEN

static const ctl_named_node_t stats_background_thread_node[] = {
    {NAME("num_threads"), CTL(stats_background_thread_num_threads)},
    {NAME("num_runs"), CTL(stats_background_thread_num_runs)},
    {NAME("run_interval"), CTL(stats_background_thread_run_interval)}};

#define OP(mtx) MUTEX_PROF_DATA_NODE(mutexes_##mtx)
MUTEX_PROF_GLOBAL_MUTEXES
#undef OP

static const ctl_named_node_t stats_mutexes_node[] = {
#define OP(mtx) {NAME(#mtx), CHILD(named, stats_mutexes_##mtx)},
    MUTEX_PROF_GLOBAL_MUTEXES
#undef OP
    {NAME("reset"), CTL(stats_mutexes_reset)}};
#undef MUTEX_PROF_DATA_NODE

static const ctl_named_node_t approximate_stats_node[] = {
    {NAME("active"), CTL(approximate_stats_active)},
};

static const ctl_named_node_t stats_node[] = {
    {NAME("allocated"), CTL(stats_allocated)},
    {NAME("active"), CTL(stats_active)},
    {NAME("metadata"), CTL(stats_metadata)},
    {NAME("metadata_edata"), CTL(stats_metadata_edata)},
    {NAME("metadata_rtree"), CTL(stats_metadata_rtree)},
    {NAME("metadata_thp"), CTL(stats_metadata_thp)},
    {NAME("resident"), CTL(stats_resident)},
    {NAME("mapped"), CTL(stats_mapped)},
    {NAME("retained"), CTL(stats_retained)},
    {NAME("pinned"), CTL(stats_pinned)},
    {NAME("background_thread"), CHILD(named, stats_background_thread)},
    {NAME("mutexes"), CHILD(named, stats_mutexes)},
    {NAME("arenas"), CHILD(indexed, stats_arenas)},
    {NAME("nhpa_shard_sets"), CTL(stats_nhpa_shard_sets)},
    {NAME("hpa_shard_sets"), CHILD(indexed, stats_hpa_shard_sets)},
    {NAME("zero_reallocs"), CTL(stats_zero_reallocs)},
};

static const ctl_named_node_t experimental_hooks_node[] = {
    {NAME("prof_backtrace"), CTL(experimental_hooks_prof_backtrace)},
    {NAME("prof_dump"), CTL(experimental_hooks_prof_dump)},
    {NAME("prof_sample"), CTL(experimental_hooks_prof_sample)},
    {NAME("prof_sample_free"), CTL(experimental_hooks_prof_sample_free)},
    {NAME("thread_event"), CTL(experimental_hooks_thread_event)},
};

static const ctl_named_node_t experimental_utilization_node[] = {
    {NAME("batch_query"), CTL(experimental_utilization_batch_query)}};

static const ctl_named_node_t experimental_prof_recent_node[] = {
    {NAME("alloc_max"), CTL(experimental_prof_recent_alloc_max)},
    {NAME("alloc_dump"), CTL(experimental_prof_recent_alloc_dump)},
};

static const ctl_named_node_t experimental_node[] = {
    {NAME("hooks"), CHILD(named, experimental_hooks)},
    {NAME("utilization"), CHILD(named, experimental_utilization)},
    {NAME("arenas_create_ext"), CTL(experimental_arenas_create_ext)},
    {NAME("prof_recent"), CHILD(named, experimental_prof_recent)},
    {NAME("prof_nmissed"), CTL(experimental_prof_nmissed)},
    {NAME("prof_bytes_missed"), CTL(experimental_prof_bytes_missed)}};

static const ctl_named_node_t hpa_shard_sets_i_node[] = {
    {NAME("size_min"), CTL(hpa_shard_sets_i_size_min)},
    {NAME("size_max"), CTL(hpa_shard_sets_i_size_max)},
    {NAME("nshards"), CTL(hpa_shard_sets_i_nshards)}};
static const ctl_named_node_t super_hpa_shard_sets_i_node[] = {
    {NAME(""), CHILD(named, hpa_shard_sets_i)}};
static const ctl_indexed_node_t hpa_shard_sets_node[] = {
    {INDEX(hpa_shard_sets_i)}};
static const ctl_named_node_t hpa_node[] = {
    {NAME("nshard_sets"), CTL(hpa_nshard_sets)},
    {NAME("shard_sets"), CHILD(indexed, hpa_shard_sets)}};

static const ctl_named_node_t root_node[] = {{NAME("version"), CTL(version)},
    {NAME("epoch"), CTL(epoch)},
    {NAME("background_thread"), CTL(background_thread)},
    {NAME("max_background_threads"), CTL(max_background_threads)},
    {NAME("timer_scale"), CTL(timer_scale)},
    {NAME("thread"), CHILD(named, thread)},
    {NAME("config"), CHILD(named, config)}, {NAME("opt"), CHILD(named, opt)},
    {NAME("tcache"), CHILD(named, tcache)}, {NAME("hpa"), CHILD(named, hpa)},
    {NAME("arena"), CHILD(indexed, arena)},
    {NAME("arenas"), CHILD(named, arenas)}, {NAME("prof"), CHILD(named, prof)},
    {NAME("stats"), CHILD(named, stats)},
    {NAME("approximate_stats"), CHILD(named, approximate_stats)},
    {NAME("experimental"), CHILD(named, experimental)}};
static const ctl_named_node_t super_root_node[] = {
    {NAME(""), CHILD(named, root)}};

#undef NAME
#undef CHILD
#undef CTL
#undef INDEX

/******************************************************************************/
/* Arena stats accumulation. */

/*
 * Sets *dst + *src non-atomically.  This is safe, since everything is
 * synchronized by the ctl mutex.
 */
static void
ctl_accum_locked_u64(locked_u64_t *dst, locked_u64_t *src) {
	locked_inc_u64_unsynchronized(dst, locked_read_u64_unsynchronized(src));
}

static void
ctl_accum_atomic_zu(atomic_zu_t *dst, atomic_zu_t *src) {
	size_t cur_dst = atomic_load_zu(dst, ATOMIC_RELAXED);
	size_t cur_src = atomic_load_zu(src, ATOMIC_RELAXED);
	atomic_store_zu(dst, cur_dst + cur_src, ATOMIC_RELAXED);
}

/******************************************************************************/
/* ctl engine: arena indexing, refresh/init, lookup, boot/fork. */

/*
 * Historical compatibility for treating arena.<narenas> as the merged
 * all-arenas entry.  New code should use MALLCTL_ARENAS_ALL.
 *
 * `narenas` must be a snapshot of ctl_arenas->narenas taken while holding
 * ctl_mtx; see ctl_narenas_get.
 */
static bool
ctl_arena_ind_is_deprecated_all(size_t i, unsigned narenas) {
	return i == narenas;
}

/*
 * `narenas` must be a snapshot of ctl_arenas->narenas taken while holding
 * ctl_mtx; see ctl_narenas_get.
 */
static bool
ctl_arena_ind_is_all(size_t i, unsigned narenas) {
	return i == MALLCTL_ARENAS_ALL
	    || ctl_arena_ind_is_deprecated_all(i, narenas);
}

/*
 * ctl_arenas->narenas may grow concurrently (arena creation in
 * ctl_arena_init); all reads must happen while ctl_mtx is held.  This
 * helper centralizes that requirement.
 */
static unsigned
ctl_narenas_get(tsdn_t *tsdn) {
	malloc_mutex_assert_owner(tsdn, &ctl_mtx);
	return ctl_arenas->narenas;
}

static unsigned
arenas_i2a_impl(size_t i, unsigned narenas, bool compat, bool validate) {
	unsigned a;

	switch (i) {
	case MALLCTL_ARENAS_ALL:
		a = 0;
		break;
	case MALLCTL_ARENAS_DESTROYED:
		a = 1;
		break;
	default:
		if (compat && ctl_arena_ind_is_deprecated_all(i, narenas)) {
			/*
			 * Provide deprecated backward compatibility for
			 * accessing the merged stats at index narenas rather
			 * than via MALLCTL_ARENAS_ALL.  This is scheduled for
			 * removal in 6.0.0.
			 */
			a = 0;
		} else if (validate && i >= narenas) {
			a = UINT_MAX;
		} else {
			/*
			 * This function should never be called for an index
			 * more than one past the range of indices that have
			 * initialized ctl data.
			 */
			assert(i < narenas || (!validate && i == narenas));
			a = (unsigned)i + 2;
		}
		break;
	}

	return a;
}

static unsigned
arenas_i2a(size_t i, unsigned narenas) {
	return arenas_i2a_impl(i, narenas, true, false);
}

static ctl_arena_t *
arenas_i_impl(tsd_t *tsd, size_t i, bool compat, bool init) {
	ctl_arena_t *ret;

	assert(!compat || !init);
	unsigned narenas = ctl_narenas_get(tsd_tsdn(tsd));

	ret = ctl_arenas->arenas[arenas_i2a_impl(i, narenas, compat, false)];
	if (init && ret == NULL) {
		if (config_stats) {
			struct container_s {
				ctl_arena_t       ctl_arena;
				ctl_arena_stats_t astats;
			};
			struct container_s *cont = (struct container_s *)
			    base_alloc(tsd_tsdn(tsd), b0get(),
			        sizeof(struct container_s), QUANTUM);
			if (cont == NULL) {
				return NULL;
			}
			ret = &cont->ctl_arena;
			ret->astats = &cont->astats;
		} else {
			ret = (ctl_arena_t *)base_alloc(tsd_tsdn(tsd), b0get(),
			    sizeof(ctl_arena_t), QUANTUM);
			if (ret == NULL) {
				return NULL;
			}
		}
		ret->arena_ind = (unsigned)i;
		ctl_arenas->arenas[arenas_i2a_impl(i, narenas, compat, false)]
		    = ret;
	}

	assert(ret == NULL ||
	    arenas_i2a(ret->arena_ind, narenas) == arenas_i2a(i, narenas));
	return ret;
}

static ctl_arena_t *
arenas_i(size_t i) {
	ctl_arena_t *ret = arenas_i_impl(tsd_fetch(), i, true, false);
	assert(ret != NULL);
	return ret;
}

static void
ctl_arena_clear(ctl_arena_t *ctl_arena) {
	ctl_arena->nthreads = 0;
	ctl_arena->dss = dss_prec_names[dss_prec_limit];
	ctl_arena->dirty_decay_ms = -1;
	ctl_arena->muzzy_decay_ms = -1;
	ctl_arena->pactive = 0;
	ctl_arena->pdirty = 0;
	ctl_arena->pmuzzy = 0;
	if (config_stats) {
		memset(ctl_arena->astats, 0, sizeof(*(ctl_arena->astats)));
	}
}

static void
ctl_arena_stats_amerge(tsdn_t *tsdn, ctl_arena_t *ctl_arena, arena_t *arena) {
	unsigned i;

	if (config_stats) {
		arena_stats_merge(tsdn, arena, &ctl_arena->nthreads,
		    &ctl_arena->dss, &ctl_arena->dirty_decay_ms,
		    &ctl_arena->muzzy_decay_ms, &ctl_arena->pactive,
		    &ctl_arena->pdirty, &ctl_arena->pmuzzy,
		    &ctl_arena->astats->astats, ctl_arena->astats->bstats,
		    ctl_arena->astats->lstats, ctl_arena->astats->estats,
		    &ctl_arena->astats->hpastats);

		for (i = 0; i < SC_NBINS; i++) {
			bin_stats_t *bstats =
			    &ctl_arena->astats->bstats[i].stats_data;
			ctl_arena->astats->allocated_small += bstats->curregs
			    * sz_index2size(i);
			ctl_arena->astats->nmalloc_small += bstats->nmalloc;
			ctl_arena->astats->ndalloc_small += bstats->ndalloc;
			ctl_arena->astats->nrequests_small += bstats->nrequests;
			ctl_arena->astats->nfills_small += bstats->nfills;
			ctl_arena->astats->nflushes_small += bstats->nflushes;
		}
	} else {
		arena_basic_stats_merge(tsdn, arena, &ctl_arena->nthreads,
		    &ctl_arena->dss, &ctl_arena->dirty_decay_ms,
		    &ctl_arena->muzzy_decay_ms, &ctl_arena->pactive,
		    &ctl_arena->pdirty, &ctl_arena->pmuzzy);
	}
}

static void
ctl_arena_stats_sdmerge(
    ctl_arena_t *ctl_sdarena, ctl_arena_t *ctl_arena, bool destroyed) {
	unsigned i;

	if (!destroyed) {
		ctl_sdarena->nthreads += ctl_arena->nthreads;
		ctl_sdarena->pactive += ctl_arena->pactive;
		ctl_sdarena->pdirty += ctl_arena->pdirty;
		ctl_sdarena->pmuzzy += ctl_arena->pmuzzy;
	} else {
		assert(ctl_arena->nthreads == 0);
		assert(ctl_arena->pactive == 0);
		/*
		 * HPA pageslabs are drained by arena_destroy(), just after this
		 * snapshot.  The PAC caches have already been purged, so any dirty
		 * pages that remain must belong to the HPA shard.
		 */
		assert(!config_stats
		    || ctl_arena->pdirty
		        == ctl_arena->astats->hpastats.psset_stats.merged
		            .ndirty);
		assert(ctl_arena->pmuzzy == 0);
	}

	if (config_stats) {
		ctl_arena_stats_t *sdstats = ctl_sdarena->astats;
		ctl_arena_stats_t *astats = ctl_arena->astats;

		if (!destroyed) {
			sdstats->astats.mapped += astats->astats.mapped;
			sdstats->astats.pa_shard_stats.pac_stats.retained +=
			    astats->astats.pa_shard_stats.pac_stats.retained;
			sdstats->astats.pa_shard_stats.pac_stats.pinned +=
			    astats->astats.pa_shard_stats.pac_stats.pinned;
			sdstats->astats.pa_shard_stats.edata_avail +=
			    astats->astats.pa_shard_stats.edata_avail;
		}

		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_dirty.npurge,
		    &astats->astats.pa_shard_stats.pac_stats.decay_dirty
		        .npurge);
		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_dirty.nmadvise,
		    &astats->astats.pa_shard_stats.pac_stats.decay_dirty
		        .nmadvise);
		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_dirty.purged,
		    &astats->astats.pa_shard_stats.pac_stats.decay_dirty
		        .purged);

		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_muzzy.npurge,
		    &astats->astats.pa_shard_stats.pac_stats.decay_muzzy
		        .npurge);
		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_muzzy.nmadvise,
		    &astats->astats.pa_shard_stats.pac_stats.decay_muzzy
		        .nmadvise);
		ctl_accum_locked_u64(&sdstats->astats.pa_shard_stats.pac_stats
		                         .decay_muzzy.purged,
		    &astats->astats.pa_shard_stats.pac_stats.decay_muzzy
		        .purged);

#define OP(mtx)                                                                \
	malloc_mutex_prof_merge(                                               \
	    &(sdstats->astats.mutex_prof_data[arena_prof_mutex_##mtx]),        \
	    &(astats->astats.mutex_prof_data[arena_prof_mutex_##mtx]));
		MUTEX_PROF_ARENA_MUTEXES
#undef OP
		if (!destroyed) {
			sdstats->astats.base += astats->astats.base;
			sdstats->astats.metadata_edata +=
			    astats->astats.metadata_edata;
			sdstats->astats.metadata_rtree +=
			    astats->astats.metadata_rtree;
			sdstats->astats.resident += astats->astats.resident;
			sdstats->astats.metadata_thp +=
			    astats->astats.metadata_thp;
			ctl_accum_atomic_zu(&sdstats->astats.internal,
			    &astats->astats.internal);
		} else {
			assert(atomic_load_zu(
			           &astats->astats.internal, ATOMIC_RELAXED)
			    == 0);
		}

		if (!destroyed) {
			sdstats->allocated_small += astats->allocated_small;
		} else {
			assert(astats->allocated_small == 0);
		}
		sdstats->nmalloc_small += astats->nmalloc_small;
		sdstats->ndalloc_small += astats->ndalloc_small;
		sdstats->nrequests_small += astats->nrequests_small;
		sdstats->nfills_small += astats->nfills_small;
		sdstats->nflushes_small += astats->nflushes_small;

		if (!destroyed) {
			sdstats->astats.allocated_large +=
			    astats->astats.allocated_large;
		} else {
			assert(astats->astats.allocated_large == 0);
		}
		sdstats->astats.nmalloc_large += astats->astats.nmalloc_large;
		sdstats->astats.ndalloc_large += astats->astats.ndalloc_large;
		sdstats->astats.nrequests_large +=
		    astats->astats.nrequests_large;
		sdstats->astats.nflushes_large += astats->astats.nflushes_large;
		ctl_accum_atomic_zu(
		    &sdstats->astats.pa_shard_stats.pac_stats.abandoned_vm,
		    &astats->astats.pa_shard_stats.pac_stats.abandoned_vm);

		sec_stats_accum(
		    &sdstats->astats.pa_shard_stats.pac_stats.pac_sec_stats,
		    &astats->astats.pa_shard_stats.pac_stats.pac_sec_stats);

		sdstats->astats.tcache_bytes += astats->astats.tcache_bytes;
		sdstats->astats.tcache_stashed_bytes +=
		    astats->astats.tcache_stashed_bytes;

		if (ctl_arena->arena_ind == 0) {
			sdstats->astats.uptime = astats->astats.uptime;
		}

		/* Merge bin stats. */
		for (i = 0; i < SC_NBINS; i++) {
			bin_stats_t *bstats = &astats->bstats[i].stats_data;
			bin_stats_t *merged = &sdstats->bstats[i].stats_data;
			merged->nmalloc += bstats->nmalloc;
			merged->ndalloc += bstats->ndalloc;
			merged->nrequests += bstats->nrequests;
			if (!destroyed) {
				merged->curregs += bstats->curregs;
			} else {
				assert(bstats->curregs == 0);
			}
			merged->nfills += bstats->nfills;
			merged->nflushes += bstats->nflushes;
			merged->nslabs += bstats->nslabs;
			merged->reslabs += bstats->reslabs;
			if (!destroyed) {
				merged->curslabs += bstats->curslabs;
				merged->nonfull_slabs += bstats->nonfull_slabs;
			} else {
				assert(bstats->curslabs == 0);
				assert(bstats->nonfull_slabs == 0);
			}
			malloc_mutex_prof_merge(&sdstats->bstats[i].mutex_data,
			    &astats->bstats[i].mutex_data);
		}

		/* Merge stats for large allocations. */
		for (i = 0; i < SC_NSIZES - SC_NBINS; i++) {
			ctl_accum_locked_u64(&sdstats->lstats[i].nmalloc,
			    &astats->lstats[i].nmalloc);
			ctl_accum_locked_u64(&sdstats->lstats[i].ndalloc,
			    &astats->lstats[i].ndalloc);
			ctl_accum_locked_u64(&sdstats->lstats[i].nrequests,
			    &astats->lstats[i].nrequests);
			if (!destroyed) {
				sdstats->lstats[i].curlextents +=
				    astats->lstats[i].curlextents;
				ctl_accum_locked_u64(&sdstats->lstats[i].active_bytes,
				    &astats->lstats[i].active_bytes);
			} else {
				assert(astats->lstats[i].curlextents == 0);
			}
		}

		/* Merge extents stats. */
		for (i = 0; i < SC_NPSIZES; i++) {
			sdstats->estats[i].ndirty += astats->estats[i].ndirty;
			sdstats->estats[i].nmuzzy += astats->estats[i].nmuzzy;
			sdstats->estats[i].nretained +=
			    astats->estats[i].nretained;
			sdstats->estats[i].npinned +=
			    astats->estats[i].npinned;
			sdstats->estats[i].dirty_bytes +=
			    astats->estats[i].dirty_bytes;
			sdstats->estats[i].muzzy_bytes +=
			    astats->estats[i].muzzy_bytes;
			sdstats->estats[i].retained_bytes +=
			    astats->estats[i].retained_bytes;
			sdstats->estats[i].pinned_bytes +=
			    astats->estats[i].pinned_bytes;
		}

		/* Merge HPA stats. */
		hpa_shard_stats_accum(&sdstats->hpastats, &astats->hpastats);
	}
}

static void
ctl_arena_refresh(tsdn_t *tsdn, arena_t *arena, ctl_arena_t *ctl_sdarena,
    unsigned i, bool destroyed) {
	ctl_arena_t *ctl_arena = arenas_i(i);

	ctl_arena_clear(ctl_arena);
	ctl_arena_stats_amerge(tsdn, ctl_arena, arena);
	/* Merge into sum stats as well. */
	ctl_arena_stats_sdmerge(ctl_sdarena, ctl_arena, destroyed);
}

static unsigned
ctl_arena_init(tsd_t *tsd, const arena_config_t *config) {
	unsigned     arena_ind;
	ctl_arena_t *ctl_arena;

	malloc_mutex_assert_owner(tsd_tsdn(tsd), &ctl_mtx);

	if ((ctl_arena = ql_last(&ctl_arenas->destroyed, destroyed_link))
	    != NULL) {
		ql_remove(&ctl_arenas->destroyed, ctl_arena, destroyed_link);
		arena_ind = ctl_arena->arena_ind;
	} else {
		arena_ind = ctl_arenas->narenas;
	}

	/* Trigger stats allocation. */
	if (arenas_i_impl(tsd, arena_ind, false, true) == NULL) {
		return UINT_MAX;
	}

	/* Initialize new arena. */
	if (arena_init(tsd_tsdn(tsd), arena_ind, config) == NULL) {
		return UINT_MAX;
	}

	if (arena_ind == ctl_arenas->narenas) {
		ctl_arenas->narenas++;
	}

	return arena_ind;
}

static void
ctl_background_thread_stats_read(tsdn_t *tsdn) {
	background_thread_stats_t *stats = &ctl_stats->background_thread;
	if (!have_background_thread
	    || background_thread_stats_read(tsdn, stats)) {
		memset(stats, 0, sizeof(background_thread_stats_t));
		nstime_init_zero(&stats->run_interval);
	}
	malloc_mutex_prof_copy(
	    &ctl_stats->mutex_prof_data[global_prof_mutex_max_per_bg_thd],
	    &stats->max_counter_per_bg_thd);
}

/*
 * Records the global HPA shard sets, if booted, in the shape they were booted
 * with.  Shard records are allocated with their live shards, so refreshing
 * them allocates nothing.  Returns true on OOM.
 */
static bool
ctl_hpa_shard_sets_init(tsdn_t *tsdn, const hpa_shard_sets_t *sets) {
	if (ctl_stats->hpa_shard_sets != NULL || sets->nsets == 0) {
		return false;
	}
	ctl_hpa_shard_set_t *csets = (ctl_hpa_shard_set_t *)base_alloc(tsdn,
	    b0get(), sets->nsets * sizeof(ctl_hpa_shard_set_t), QUANTUM);
	if (csets == NULL) {
		return true;
	}
	for (unsigned i = 0; i < sets->nsets; i++) {
		csets[i].size_max = sets->sets[i].size_max;
		csets[i].nshards = sets->sets[i].nshards;
		csets[i].shards = sets->sets[i].shards;
	}
	ctl_stats->hpa_shard_sets = csets;
	ctl_stats->nhpa_shard_sets = sets->nsets;
	return false;
}

static void
ctl_hpa_stats_accum(ctl_hpa_stats_t *dst, ctl_hpa_stats_t *src) {
	hpa_shard_stats_accum(&dst->hpastats, &src->hpastats);
	for (unsigned i = 0; i < mutex_prof_num_hpa_shard_mutexes; i++) {
		malloc_mutex_prof_merge(
		    &dst->mutex_prof_data[i], &src->mutex_prof_data[i]);
	}
}

/*
 * Reads shard j of shard_set into its record, and adds it to the total of cset,
 * the shard set's record.  A shard that has not been created is skipped:
 * created shards are never destroyed, so every existing record remains valid.
 */
static void
ctl_hpa_shard_refresh(tsdn_t *tsdn, hpa_shard_set_t *shard_set, unsigned j,
    ctl_hpa_shard_set_t *cset) {
	hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
	    &shard_set->shards[j], ATOMIC_ACQUIRE);
	if (shard == NULL) {
		return;
	}
	ctl_hpa_shard_t *cshard = ctl_hpa_shard_record(shard);
	memset(&cshard->stats, 0, sizeof(cshard->stats));
	cshard->initialized = !hpa_shard_set_shard_stats_merge(tsdn, shard_set,
	    j, &cshard->stats.hpastats, cshard->stats.mutex_prof_data);
	assert(cshard->initialized);
	ctl_hpa_stats_accum(&cset->stats, &cshard->stats);
}

/*
 * The global HPA shard sets belong to no arena.  They are reported on their
 * own, and added to the merged arena.
 */
static void
ctl_hpa_shard_sets_refresh(tsdn_t *tsdn, ctl_arena_t *ctl_sarena) {
	hpa_shard_sets_t *sets = &hpa_shard_sets_global;

	/*
	 * Like an arena's own shard, the sets' dirty pages count in the merged
	 * arena's dirty pages regardless of stats, and with stats in its
	 * resident bytes.
	 */
	size_t ndirty = hpa_shard_sets_ndirty(sets);
	ctl_sarena->pdirty += ndirty;
	if (!config_stats) {
		return;
	}
	ctl_sarena->astats->astats.resident += ndirty << LG_PAGE;

	/* The sets boot before ctl_init(), which recorded them. */
	assert(ctl_stats->nhpa_shard_sets == sets->nsets);
	for (unsigned i = 0; i < ctl_stats->nhpa_shard_sets; i++) {
		ctl_hpa_shard_set_t *cset = &ctl_stats->hpa_shard_sets[i];
		memset(&cset->stats, 0, sizeof(cset->stats));
		for (unsigned j = 0; j < cset->nshards; j++) {
			ctl_hpa_shard_refresh(tsdn, &sets->sets[i], j, cset);
		}
		/* The shard set's total, once, into the merged arena. */
		ctl_arena_stats_t *sastats = ctl_sarena->astats;
		hpa_shard_stats_accum(
		    &sastats->hpastats, &cset->stats.hpastats);
#define OP(mtx)                                                                \
	malloc_mutex_prof_merge(                                               \
	    &sastats->astats.mutex_prof_data[arena_prof_mutex_##mtx],          \
	    &cset->stats.mutex_prof_data[hpa_shard_prof_mutex_##mtx]);
		MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
	}
}

static ctl_hpa_shard_set_t *
ctl_hpa_shard_set(size_t i) {
	assert(i < ctl_stats->nhpa_shard_sets);
	return &ctl_stats->hpa_shard_sets[i];
}

/* Shard j of set i, whose statistics are zeroes if not created yet. */
static ctl_hpa_shard_t *
ctl_hpa_shard(size_t i, size_t j) {
	static ctl_hpa_shard_t empty;
	ctl_hpa_shard_set_t *cset = ctl_hpa_shard_set(i);
	assert(j < cset->nshards);
	hpa_shard_t *shard = (hpa_shard_t *)atomic_load_p(
	    &cset->shards[j], ATOMIC_ACQUIRE);
	return shard == NULL ? &empty : ctl_hpa_shard_record(shard);
}

static void
ctl_refresh(tsdn_t *tsdn) {
	malloc_mutex_assert_owner(tsdn, &ctl_mtx);
	/*
	 * We are guaranteed that `ctl_arenas->narenas` will not change
	 * underneath us since we hold `ctl_mtx` for the duration of this
	 * function. Unfortunately static analysis tools do not understand this,
	 * so we are extracting `narenas` into a local variable solely for the
	 * sake of exposing this information to such tools.
	 */
	const unsigned narenas = ctl_arenas->narenas;
	assert(narenas > 0);
	ctl_arena_t *ctl_sarena = arenas_i(MALLCTL_ARENAS_ALL);
	VARIABLE_ARRAY_UNSAFE(arena_t *, tarenas, narenas);

	/*
	 * Clear sum stats, since they will be merged into by
	 * ctl_arena_refresh().
	 */
	ctl_arena_clear(ctl_sarena);

	for (unsigned i = 0; i < narenas; i++) {
		tarenas[i] = arena_get(tsdn, i, false);
	}

	for (unsigned i = 0; i < narenas; i++) {
		ctl_arena_t *ctl_arena = arenas_i(i);
		bool         initialized = (tarenas[i] != NULL);

		ctl_arena->initialized = initialized;
		if (initialized) {
			ctl_arena_refresh(
			    tsdn, tarenas[i], ctl_sarena, i, false);
		}
	}

	ctl_hpa_shard_sets_refresh(tsdn, ctl_sarena);

	if (config_stats) {
		ctl_stats->allocated = ctl_sarena->astats->allocated_small
		    + ctl_sarena->astats->astats.allocated_large;
		ctl_stats->active = (ctl_sarena->pactive << LG_PAGE);
		ctl_stats->metadata = ctl_sarena->astats->astats.base
		    + atomic_load_zu(
		        &ctl_sarena->astats->astats.internal, ATOMIC_RELAXED);
		ctl_stats->metadata_edata =
		    ctl_sarena->astats->astats.metadata_edata;
		ctl_stats->metadata_rtree =
		    ctl_sarena->astats->astats.metadata_rtree;
		ctl_stats->resident = ctl_sarena->astats->astats.resident;
		ctl_stats->metadata_thp =
		    ctl_sarena->astats->astats.metadata_thp;
		ctl_stats->mapped = ctl_sarena->astats->astats.mapped;
		ctl_stats->retained = ctl_sarena->astats->astats.pa_shard_stats
		                          .pac_stats.retained;
		ctl_stats->pinned = ctl_sarena->astats->astats.pa_shard_stats
		                        .pac_stats.pinned;

		ctl_background_thread_stats_read(tsdn);

#define READ_GLOBAL_MUTEX_PROF_DATA(i, mtx)                                    \
	malloc_mutex_lock(tsdn, &mtx);                                         \
	malloc_mutex_prof_read(tsdn, &ctl_stats->mutex_prof_data[i], &mtx);    \
	malloc_mutex_unlock(tsdn, &mtx);

		if (config_prof && opt_prof) {
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof, bt2gctx_mtx);
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof_thds_data, tdatas_mtx);
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof_dump, prof_dump_mtx);
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof_recent_alloc,
			    prof_recent_alloc_mtx);
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof_recent_dump,
			    prof_recent_dump_mtx);
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_prof_stats, prof_stats_mtx);
		}
		if (have_background_thread) {
			READ_GLOBAL_MUTEX_PROF_DATA(
			    global_prof_mutex_background_thread,
			    background_thread_lock);
		} else {
			memset(&ctl_stats->mutex_prof_data
			           [global_prof_mutex_background_thread],
			    0, sizeof(mutex_prof_data_t));
		}
		/* We own ctl mutex already. */
		malloc_mutex_prof_read(tsdn,
		    &ctl_stats->mutex_prof_data[global_prof_mutex_ctl],
		    &ctl_mtx);
#undef READ_GLOBAL_MUTEX_PROF_DATA
	}
	ctl_arenas->epoch++;
}

static bool
ctl_init(tsd_t *tsd) {
	bool    ret;
	tsdn_t *tsdn = tsd_tsdn(tsd);

	malloc_mutex_lock(tsdn, &ctl_mtx);
	if (!ctl_initialized) {
		ctl_arena_t *ctl_sarena, *ctl_darena;
		unsigned     i;

		/*
		 * Allocate demand-zeroed space for pointers to the full
		 * range of supported arena indices.
		 */
		if (ctl_arenas == NULL) {
			ctl_arenas = (ctl_arenas_t *)base_alloc(
			    tsdn, b0get(), sizeof(ctl_arenas_t), QUANTUM);
			if (ctl_arenas == NULL) {
				ret = true;
				goto label_return;
			}
		}

		if (config_stats && ctl_stats == NULL) {
			ctl_stats = (ctl_stats_t *)base_alloc(
			    tsdn, b0get(), sizeof(ctl_stats_t), QUANTUM);
			if (ctl_stats == NULL) {
				ret = true;
				goto label_return;
			}
		}

		if (config_stats
		    && ctl_hpa_shard_sets_init(tsdn, &hpa_shard_sets_global)) {
			ret = true;
			goto label_return;
		}

		/*
		 * Allocate space for the current full range of arenas
		 * here rather than doing it lazily elsewhere, in order
		 * to limit when OOM-caused errors can occur.
		 */
		if ((ctl_sarena = arenas_i_impl(
		         tsd, MALLCTL_ARENAS_ALL, false, true))
		    == NULL) {
			ret = true;
			goto label_return;
		}
		ctl_sarena->initialized = true;

		if ((ctl_darena = arenas_i_impl(
		         tsd, MALLCTL_ARENAS_DESTROYED, false, true))
		    == NULL) {
			ret = true;
			goto label_return;
		}
		ctl_arena_clear(ctl_darena);
		/*
		 * Don't toggle ctl_darena to initialized until an arena is
		 * actually destroyed, so that arena.<i>.initialized can be used
		 * to query whether the stats are relevant.
		 */

		ctl_arenas->narenas = narenas_total_get();
		for (i = 0; i < ctl_arenas->narenas; i++) {
			if (arenas_i_impl(tsd, i, false, true) == NULL) {
				ret = true;
				goto label_return;
			}
		}

		ql_new(&ctl_arenas->destroyed);
		ctl_refresh(tsdn);

		ctl_initialized = true;
	}

	ret = false;
label_return:
	malloc_mutex_unlock(tsdn, &ctl_mtx);
	return ret;
}

/*
 * Looks up name below starting_node, which the first miblen components of mib
 * lead to, and appends the components of name to mib.  *miblenp is the room in
 * mib on entry, and its length on success.
 */
static int
ctl_lookup(tsdn_t *tsdn, const ctl_named_node_t *starting_node,
    const char *name, const ctl_named_node_t **ending_nodep, size_t *mib,
    size_t miblen, size_t *miblenp) {
	int                     ret;
	const char             *elm, *tdot, *dot;
	size_t                  elen, i, j;
	const ctl_named_node_t *node;

	elm = name;
	/* Equivalent to strchrnul(). */
	dot = ((tdot = strchr(elm, '.')) != NULL) ? tdot : strchr(elm, '\0');
	elen = (size_t)((uintptr_t)dot - (uintptr_t)elm);
	if (elen == 0) {
		ret = ENOENT;
		goto label_return;
	}
	node = starting_node;
	for (i = miblen; i < *miblenp; i++) {
		assert(node);
		assert(node->nchildren > 0);
		if (ctl_named_node(node->children) != NULL) {
			const ctl_named_node_t *pnode = node;

			/* Children are named. */
			for (j = 0; j < node->nchildren; j++) {
				const ctl_named_node_t *child =
				    ctl_named_children(node, j);
				if (strlen(child->name) == elen
				    && strncmp(elm, child->name, elen) == 0) {
					node = child;
					mib[i] = j;
					break;
				}
			}
			if (node == pnode) {
				ret = ENOENT;
				goto label_return;
			}
		} else {
			uintmax_t                 index;
			const ctl_indexed_node_t *inode;

			/* Children are indexed. */
			index = malloc_strtoumax(elm, NULL, 10);
			if (index == UINTMAX_MAX || index > SIZE_T_MAX) {
				ret = ENOENT;
				goto label_return;
			}

			inode = ctl_indexed_node(node->children);
			node = inode->index(tsdn, mib, i, (size_t)index);
			if (node == NULL) {
				ret = ENOENT;
				goto label_return;
			}

			mib[i] = (size_t)index;
		}

		/* Reached the end? */
		if (node->ctl != NULL || *dot == '\0') {
			/* Terminal node. */
			if (*dot != '\0') {
				/*
				 * The name contains more elements than are
				 * in this path through the tree.
				 */
				ret = ENOENT;
				goto label_return;
			}
			/* Complete lookup successful. */
			*miblenp = i + 1;
			break;
		}

		/* Update elm. */
		elm = &dot[1];
		dot = ((tdot = strchr(elm, '.')) != NULL) ? tdot
		                                          : strchr(elm, '\0');
		elen = (size_t)((uintptr_t)dot - (uintptr_t)elm);
	}
	if (ending_nodep != NULL) {
		*ending_nodep = node;
	}

	ret = 0;
label_return:
	return ret;
}

int
ctl_byname(tsd_t *tsd, const char *name, void *oldp, size_t *oldlenp,
    void *newp, size_t newlen) {
	int                     ret;
	size_t                  depth;
	size_t                  mib[CTL_MAX_DEPTH];
	const ctl_named_node_t *node;

	if (!ctl_initialized && ctl_init(tsd)) {
		ret = EAGAIN;
		goto label_return;
	}

	depth = CTL_MAX_DEPTH;
	ret = ctl_lookup(
	    tsd_tsdn(tsd), super_root_node, name, &node, mib, 0, &depth);
	if (ret != 0) {
		goto label_return;
	}

	if (node != NULL && node->ctl) {
		ret = node->ctl(tsd, mib, depth, oldp, oldlenp, newp, newlen);
	} else {
		/* The name refers to a partial path through the ctl tree. */
		ret = ENOENT;
	}

label_return:
	return (ret);
}

int
ctl_nametomib(tsd_t *tsd, const char *name, size_t *mibp, size_t *miblenp) {
	int ret;

	if (!ctl_initialized && ctl_init(tsd)) {
		ret = EAGAIN;
		goto label_return;
	}

	ret = ctl_lookup(
	    tsd_tsdn(tsd), super_root_node, name, NULL, mibp, 0, miblenp);
label_return:
	return (ret);
}

static int
ctl_lookupbymib(tsdn_t *tsdn, const ctl_named_node_t **ending_nodep,
    const size_t *mib, size_t miblen) {
	int ret;

	const ctl_named_node_t *node = super_root_node;
	for (size_t i = 0; i < miblen; i++) {
		assert(node);
		assert(node->nchildren > 0);
		if (ctl_named_node(node->children) != NULL) {
			/* Children are named. */
			if (node->nchildren <= mib[i]) {
				ret = ENOENT;
				goto label_return;
			}
			node = ctl_named_children(node, mib[i]);
		} else {
			const ctl_indexed_node_t *inode;

			/* Indexed element. */
			inode = ctl_indexed_node(node->children);
			node = inode->index(tsdn, mib, i, mib[i]);
			if (node == NULL) {
				ret = ENOENT;
				goto label_return;
			}
		}
	}
	assert(ending_nodep != NULL);
	*ending_nodep = node;
	ret = 0;

label_return:
	return (ret);
}

int
ctl_bymib(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	int                     ret;
	const ctl_named_node_t *node;

	if (!ctl_initialized && ctl_init(tsd)) {
		ret = EAGAIN;
		goto label_return;
	}

	ret = ctl_lookupbymib(tsd_tsdn(tsd), &node, mib, miblen);
	if (ret != 0) {
		goto label_return;
	}

	/* Call the ctl function. */
	if (node && node->ctl) {
		ret = node->ctl(tsd, mib, miblen, oldp, oldlenp, newp, newlen);
	} else {
		/* Partial MIB. */
		ret = ENOENT;
	}

label_return:
	return (ret);
}

int
ctl_mibnametomib(
    tsd_t *tsd, size_t *mib, size_t miblen, const char *name, size_t *miblenp) {
	int                     ret;
	const ctl_named_node_t *node;

	if (!ctl_initialized && ctl_init(tsd)) {
		ret = EAGAIN;
		goto label_return;
	}

	ret = ctl_lookupbymib(tsd_tsdn(tsd), &node, mib, miblen);
	if (ret != 0) {
		goto label_return;
	}
	if (node == NULL || node->ctl != NULL) {
		ret = ENOENT;
		goto label_return;
	}

	assert(miblenp != NULL);
	assert(*miblenp >= miblen);
	ret = ctl_lookup(tsd_tsdn(tsd), node, name, NULL, mib, miblen, miblenp);
label_return:
	return (ret);
}

int
ctl_bymibname(tsd_t *tsd, size_t *mib, size_t miblen, const char *name,
    size_t *miblenp, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	int                     ret;
	const ctl_named_node_t *node;

	if (!ctl_initialized && ctl_init(tsd)) {
		ret = EAGAIN;
		goto label_return;
	}

	ret = ctl_lookupbymib(tsd_tsdn(tsd), &node, mib, miblen);
	if (ret != 0) {
		goto label_return;
	}
	if (node == NULL || node->ctl != NULL) {
		ret = ENOENT;
		goto label_return;
	}

	assert(miblenp != NULL);
	assert(*miblenp >= miblen);
	/*
	 * The same node supplies the starting node and stores the ending node.
	 */
	ret = ctl_lookup(
	    tsd_tsdn(tsd), node, name, &node, mib, miblen, miblenp);
	if (ret != 0) {
		goto label_return;
	}

	if (node != NULL && node->ctl) {
		ret = node->ctl(
		    tsd, mib, *miblenp, oldp, oldlenp, newp, newlen);
	} else {
		/* The name refers to a partial path through the ctl tree. */
		ret = ENOENT;
	}

label_return:
	return (ret);
}

/* Read from the ctl snapshot already initialized by stats_print(). */
size_t
ctl_arena_lextent_allocated(unsigned arena_ind, unsigned lextent_ind) {
	assert(lextent_ind < SC_NSIZES - SC_NBINS);
	tsd_t *tsd = tsd_fetch();
	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	assert(arena_ind == MALLCTL_ARENAS_ALL
	    || arena_ind == MALLCTL_ARENAS_DESTROYED
	    || arena_ind <= ctl_narenas_get(tsd_tsdn(tsd)));
	size_t allocated = (size_t)locked_read_u64_unsynchronized(
	    &arenas_i(arena_ind)->astats->lstats[lextent_ind].active_bytes);
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return allocated;
}

bool
ctl_boot(void) {
	if (malloc_mutex_init(&ctl_mtx, "ctl", WITNESS_RANK_CTL,
	        malloc_mutex_rank_exclusive)) {
		return true;
	}

	ctl_initialized = false;

	return false;
}

void
ctl_prefork(tsdn_t *tsdn) {
	malloc_mutex_prefork(tsdn, &ctl_mtx);
}

void
ctl_postfork_parent(tsdn_t *tsdn) {
	malloc_mutex_postfork_parent(tsdn, &ctl_mtx);
}

void
ctl_postfork_child(tsdn_t *tsdn) {
	malloc_mutex_postfork_child(tsdn, &ctl_mtx);
}

void
ctl_mtx_assert_held(tsdn_t *tsdn) {
	malloc_mutex_assert_owner(tsdn, &ctl_mtx);
}

/******************************************************************************/
/* *_ctl() functions. */

static inline int
ctl_writeonly(void *oldp, size_t *oldlenp) {
	if (oldp != NULL || oldlenp != NULL) {
		return EPERM;
	}
	return 0;
}

static inline int
ctl_assured_write(void *dst, size_t dst_size, const void *newp,
    size_t newlen) {
	if (newp == NULL || newlen != dst_size) {
		return EINVAL;
	}
	memcpy(dst, newp, dst_size);
	return 0;
}

static inline int
ctl_read(void *oldp, size_t *oldlenp, const void *src, size_t src_size) {
	if (oldp == NULL || oldlenp == NULL) {
		return 0;
	}
	const size_t oldlen = *oldlenp;
	if (oldlen != src_size) {
		size_t copylen = (src_size <= oldlen) ? src_size : oldlen;
		memcpy(oldp, src, copylen);
		*oldlenp = copylen;
		return EINVAL;
	}
	memcpy(oldp, src, src_size);
	return 0;
}

static inline int
ctl_write(void *dst, size_t dst_size, const void *newp, size_t newlen) {
	if (newp == NULL) {
		return 0;
	}
	if (newlen != dst_size) {
		return EINVAL;
	}
	memcpy(dst, newp, dst_size);
	return 0;
}

JET_EXTERN int
ctl_readonly(const void *newp, size_t newlen) {
	if (newp != NULL || newlen != 0) {
		return EPERM;
	}
	return 0;
}

JET_EXTERN int
ctl_neither_read_nor_write(void *oldp, size_t *oldlenp, const void *newp,
    size_t newlen) {
	if (oldp != NULL || oldlenp != NULL || newp != NULL || newlen != 0) {
		return EPERM;
	}
	return 0;
}

JET_EXTERN int
ctl_read_xor_write(void *oldp, size_t *oldlenp, const void *newp,
    size_t newlen) {
	if ((oldp != NULL && oldlenp != NULL)
	    && (newp != NULL || newlen != 0)) {
		return EPERM;
	}
	return 0;
}

JET_EXTERN int
ctl_verify_read(void *oldp, size_t *oldlenp, size_t expected_size) {
	if (oldp == NULL || oldlenp == NULL || *oldlenp != expected_size) {
		if (oldlenp != NULL) {
			*oldlenp = 0;
		}
		return EINVAL;
	}
	return 0;
}

JET_EXTERN int
ctl_mib_unsigned(unsigned *dst, const size_t *mib, size_t mib_index) {
	const size_t value = mib[mib_index];
	if (value > UINT_MAX) {
		return EFAULT;
	}
	*dst = (unsigned)value;
	return 0;
}

/*
 * There's a lot of code duplication in the following macros due to limitations
 * in how nested cpp macros are expanded.
 */
#define CTL_RO_CGEN(c, n, v, t)                                                \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {          \
		if (!(c)) {                                                    \
			return ENOENT;                                         \
		}                                                              \
		malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);                    \
		int ret = ctl_readonly(newp, newlen);                          \
		if (ret == 0) {                                                \
			t oldval = (v);                                        \
			ret = ctl_read(oldp, oldlenp, &oldval, sizeof(t));     \
		}                                                              \
		malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);                  \
		return ret;                                                    \
	}

#define CTL_RO_GEN(n, v, t)                                                    \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {          \
		malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);                    \
		int ret = ctl_readonly(newp, newlen);                          \
		if (ret == 0) {                                                \
			t oldval = (v);                                        \
			ret = ctl_read(oldp, oldlenp, &oldval, sizeof(t));     \
		}                                                              \
		malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);                  \
		return ret;                                                    \
	}

/*
 * ctl_mtx is not acquired, under the assumption that no pertinent data will
 * mutate during the call.
 */
#define CTL_RO_NL_CGEN(c, n, v, t)                                             \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {          \
		if (!(c)) {                                                    \
			return ENOENT;                                         \
		}                                                              \
		int ret = ctl_readonly(newp, newlen);                          \
		if (ret == 0) {                                                \
			t oldval = (v);                                        \
			ret = ctl_read(oldp, oldlenp, &oldval, sizeof(t));     \
		}                                                              \
		return ret;                                                    \
	}

#define CTL_RO_NL_GEN(n, v, t)                                                 \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {          \
		int ret = ctl_readonly(newp, newlen);                          \
		if (ret == 0) {                                                \
			t oldval = (v);                                        \
			ret = ctl_read(oldp, oldlenp, &oldval, sizeof(t));     \
		}                                                              \
		return ret;                                                    \
	}

#define CTL_RO_CONFIG_GEN(n, t)                                                \
	static int n##_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,       \
	    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {          \
		int ret = ctl_readonly(newp, newlen);                          \
		if (ret == 0) {                                                \
			t oldval = n;                                          \
			ret = ctl_read(oldp, oldlenp, &oldval, sizeof(t));     \
		}                                                              \
		return ret;                                                    \
	}

/******************************************************************************/
/* Top-level handlers: version, epoch, background_thread. */

CTL_RO_NL_GEN(version, JEMALLOC_VERSION, const char *)

static int
epoch_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	UNUSED uint64_t newval;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	int ret = ctl_write(&newval, sizeof(newval), newp, newlen);
	if (ret == 0) {
		if (newp != NULL) {
			ctl_refresh(tsd_tsdn(tsd));
		}
		ret = ctl_read(oldp, oldlenp, &ctl_arenas->epoch,
		    sizeof(ctl_arenas->epoch));
	}

	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
background_thread_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	int  ret;
	bool oldval = false;

	if (!have_background_thread) {
		return ENOENT;
	}
	background_thread_ctl_init(tsd_tsdn(tsd));

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	malloc_mutex_lock(tsd_tsdn(tsd), &background_thread_lock);

	if (newp != NULL && newlen != sizeof(bool)) {
		ret = EINVAL;
		goto label_return;
	}
	oldval = background_thread_enabled();
	ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret != 0 || newp == NULL) {
		goto label_return;
	}

	bool newval;
	memcpy(&newval, newp, sizeof(newval));
	if (newval != oldval) {
		background_thread_enabled_set(tsd_tsdn(tsd), newval);
		if (newval) {
			if (background_threads_enable(tsd)) {
				ret = EFAULT;
			}
		} else {
			if (background_threads_disable(tsd)) {
				ret = EFAULT;
			}
		}
	}
label_return:
	malloc_mutex_unlock(tsd_tsdn(tsd), &background_thread_lock);
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);

	return ret;
}

static int
max_background_threads_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	int    ret;
	size_t oldval = 0;

	if (!have_background_thread) {
		return ENOENT;
	}
	background_thread_ctl_init(tsd_tsdn(tsd));

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	malloc_mutex_lock(tsd_tsdn(tsd), &background_thread_lock);

	if (newp != NULL && newlen != sizeof(size_t)) {
		ret = EINVAL;
		goto label_return;
	}
	oldval = max_background_threads;
	ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret != 0 || newp == NULL) {
		goto label_return;
	}

	size_t newval;
	memcpy(&newval, newp, sizeof(newval));
	if (newval == oldval) {
		goto label_return;
	}
	if (newval > opt_max_background_threads || newval == 0) {
		ret = EINVAL;
		goto label_return;
	}
	if (background_thread_enabled()) {
		background_thread_enabled_set(tsd_tsdn(tsd), false);
		if (background_threads_disable(tsd)) {
			ret = EFAULT;
			goto label_return;
		}
		max_background_threads = newval;
		background_thread_enabled_set(tsd_tsdn(tsd), true);
		if (background_threads_enable(tsd)) {
			ret = EFAULT;
			goto label_return;
		}
	} else {
		max_background_threads = newval;
	}
label_return:
	malloc_mutex_unlock(tsd_tsdn(tsd), &background_thread_lock);
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);

	return ret;
}

static int
timer_scale_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned oldval = (unsigned)timer_scale_get();
	int      ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret == 0 && newp != NULL) {
		unsigned newval;
		ret = ctl_write(&newval, sizeof(newval), newp, newlen);
		if (ret == 0) {
			if (newval == 0 || newval > TIMER_SCALE_MAX) {
				ret = EINVAL;
			} else {
				atomic_store_u(
				    &timer_scale, newval, ATOMIC_RELAXED);
			}
		}
	}
	return ret;
}

/******************************************************************************/
/* config.* handlers. */

CTL_RO_CONFIG_GEN(config_cache_oblivious, bool)
CTL_RO_CONFIG_GEN(config_debug, bool)
CTL_RO_CONFIG_GEN(config_fill, bool)
CTL_RO_CONFIG_GEN(config_infallible_new, bool)
CTL_RO_CONFIG_GEN(config_lazy_lock, bool)
CTL_RO_CONFIG_GEN(config_malloc_conf, const char *)
CTL_RO_CONFIG_GEN(config_opt_safety_checks, bool)
CTL_RO_CONFIG_GEN(config_prof, bool)
CTL_RO_CONFIG_GEN(config_prof_libgcc, bool)
CTL_RO_CONFIG_GEN(config_prof_libunwind, bool)
CTL_RO_CONFIG_GEN(config_stats, bool)
CTL_RO_CONFIG_GEN(config_utrace, bool)
CTL_RO_CONFIG_GEN(config_xmalloc, bool)

/******************************************************************************/
/* opt.* handlers. */

CTL_RO_NL_GEN(opt_abort, opt_abort, bool)
CTL_RO_NL_GEN(opt_abort_conf, opt_abort_conf, bool)
#ifdef DYNAMIC_PAGE_SIZE
CTL_RO_NL_GEN(opt_lg_page, opt_lg_page, unsigned)
#endif /* DYNAMIC_PAGE_SIZE */
CTL_RO_NL_GEN(opt_cache_oblivious, opt_cache_oblivious, bool)
CTL_RO_NL_GEN(
    opt_debug_double_free_max_scan, opt_debug_double_free_max_scan, unsigned)
CTL_RO_NL_GEN(opt_trust_madvise, opt_trust_madvise, bool)
CTL_RO_NL_GEN(opt_experimental_hpa_start_huge_if_thp_always,
    opt_experimental_hpa_start_huge_if_thp_always, bool)
CTL_RO_NL_GEN(opt_experimental_hpa_enforce_hugify,
    opt_experimental_hpa_enforce_hugify, bool)
CTL_RO_NL_GEN(opt_experimental_hpa_sec_trim,
    opt_hpa_sec_opts.experimental_trim, bool)
CTL_RO_NL_GEN(opt_confirm_conf, opt_confirm_conf, bool)

/* HPA options. */
CTL_RO_NL_GEN(opt_hpa, opt_hpa, bool)
CTL_RO_NL_GEN(
    opt_hpa_hugification_threshold, opt_hpa_opts.hugification_threshold, size_t)
CTL_RO_NL_GEN(opt_hpa_hugify_delay_ms, opt_hpa_opts.hugify_delay_ms, uint64_t)
CTL_RO_NL_GEN(opt_hpa_hugify_sync, opt_hpa_opts.hugify_sync, bool)
CTL_RO_NL_GEN(
    opt_hpa_min_purge_interval_ms, opt_hpa_opts.min_purge_interval_ms, uint64_t)
CTL_RO_NL_GEN(opt_hpa_purge_threshold, opt_hpa_opts.purge_threshold, size_t)
CTL_RO_NL_GEN(opt_hpa_hugify_style,
    hpa_hugify_style_names[opt_hpa_opts.hugify_style], const char *)
/*
 * This will have to change before we publicly document this option; fxp_t and
 * its representation are internal implementation details.
 */
CTL_RO_NL_GEN(opt_hpa_dirty_mult, opt_hpa_opts.dirty_mult, fxp_t)
CTL_RO_NL_GEN(opt_hpa_slab_max_alloc, opt_hpa_opts.slab_max_alloc, size_t)

/* HPA SEC options */
CTL_RO_NL_GEN(opt_hpa_sec_nshards, opt_hpa_sec_opts.nshards, size_t)
CTL_RO_NL_GEN(opt_hpa_sec_max_alloc, opt_hpa_sec_opts.max_alloc, size_t)
CTL_RO_NL_GEN(opt_hpa_sec_max_bytes, opt_hpa_sec_opts.max_bytes, size_t)
CTL_RO_NL_GEN(opt_hpa_shard_sets, opt_hpa_shard_sets, bool)

CTL_RO_NL_GEN(hpa_nshard_sets, hpa_shard_sets_global.nsets, unsigned)
CTL_RO_NL_GEN(hpa_shard_sets_i_size_min,
    mib[2] == 0 ? 1 : hpa_shard_sets_global.sets[mib[2] - 1].size_max + 1,
    size_t)
CTL_RO_NL_GEN(hpa_shard_sets_i_size_max,
    hpa_shard_sets_global.sets[mib[2]].size_max, size_t)
CTL_RO_NL_GEN(hpa_shard_sets_i_nshards,
    hpa_shard_sets_global.sets[mib[2]].nshards, unsigned)

static const ctl_named_node_t *
hpa_shard_sets_i_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	return i < hpa_shard_sets_global.nsets ? super_hpa_shard_sets_i_node
	                                       : NULL;
}
CTL_RO_NL_GEN(opt_experimental_pac_sec_nshards,
    opt_pac_sec_opts.nshards, size_t)
CTL_RO_NL_GEN(opt_experimental_pac_sec_max_alloc,
    opt_pac_sec_opts.max_alloc, size_t)
CTL_RO_NL_GEN(opt_experimental_pac_sec_max_bytes,
    opt_pac_sec_opts.max_bytes, size_t)
CTL_RO_NL_GEN(opt_huge_arena_pac_thp, opt_huge_arena_pac_thp, bool)
CTL_RO_NL_GEN(
    opt_metadata_thp, metadata_thp_mode_names[opt_metadata_thp], const char *)
CTL_RO_NL_GEN(opt_retain, opt_retain, bool)
CTL_RO_NL_GEN(opt_dss, opt_dss, const char *)
CTL_RO_NL_GEN(opt_narenas, opt_narenas, unsigned)
CTL_RO_NL_GEN(
    opt_percpu_arena, percpu_arena_mode_names[opt_percpu_arena], const char *)
CTL_RO_NL_GEN(opt_mutex_max_spin, opt_mutex_max_spin, int64_t)
CTL_RO_NL_GEN(opt_oversize_threshold, opt_oversize_threshold, size_t)
CTL_RO_NL_GEN(opt_background_thread, opt_background_thread, bool)
CTL_RO_NL_GEN(opt_max_background_threads, opt_max_background_threads, size_t)
CTL_RO_NL_GEN(opt_dirty_decay_ms, opt_dirty_decay_ms, ssize_t)
CTL_RO_NL_GEN(opt_muzzy_decay_ms, opt_muzzy_decay_ms, ssize_t)
CTL_RO_NL_GEN(opt_stats_print, opt_stats_print, bool)
CTL_RO_NL_GEN(opt_stats_print_opts, opt_stats_print_opts, const char *)
CTL_RO_NL_GEN(opt_stats_interval, opt_stats_interval, int64_t)
CTL_RO_NL_GEN(opt_stats_interval_opts, opt_stats_interval_opts, const char *)
CTL_RO_NL_CGEN(config_fill, opt_junk, opt_junk, const char *)
CTL_RO_NL_CGEN(config_fill, opt_zero, opt_zero, bool)
CTL_RO_NL_CGEN(config_utrace, opt_utrace, opt_utrace, bool)
CTL_RO_NL_CGEN(config_xmalloc, opt_xmalloc, opt_xmalloc, bool)
CTL_RO_NL_GEN(opt_tcache, opt_tcache, bool)
CTL_RO_NL_GEN(opt_tcache_max, opt_tcache_max, size_t)
CTL_RO_NL_GEN(opt_tcache_gc_incr_bytes, opt_tcache_gc_incr_bytes, size_t)
CTL_RO_NL_GEN(opt_timer_scale, opt_timer_scale, unsigned)
CTL_RO_NL_GEN(opt_thp, thp_mode_names[opt_thp], const char *)
CTL_RO_NL_GEN(
    opt_lg_extent_max_active_fit, opt_lg_extent_max_active_fit, size_t)
CTL_RO_NL_GEN(
    opt_process_madvise_max_batch, opt_process_madvise_max_batch, size_t)
CTL_RO_NL_CGEN(config_prof, opt_prof, opt_prof, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_prefix, opt_prof_prefix, const char *)
CTL_RO_NL_CGEN(config_prof, opt_prof_active, opt_prof_active, bool)
CTL_RO_NL_CGEN(
    config_prof, opt_prof_thread_active_init, opt_prof_thread_active_init, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_bt_max, opt_prof_bt_max, unsigned)
CTL_RO_NL_CGEN(config_prof, opt_lg_prof_sample, opt_lg_prof_sample, size_t)
CTL_RO_NL_CGEN(config_prof, opt_prof_accum, opt_prof_accum, bool)
CTL_RO_NL_CGEN(
    config_prof, opt_prof_pid_namespace, opt_prof_pid_namespace, bool)
CTL_RO_NL_CGEN(config_prof, opt_lg_prof_interval, opt_lg_prof_interval, ssize_t)
CTL_RO_NL_CGEN(config_prof, opt_prof_gdump, opt_prof_gdump, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_final, opt_prof_final, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_leak, opt_prof_leak, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_leak_error, opt_prof_leak_error, bool)
CTL_RO_NL_CGEN(
    config_prof, opt_prof_recent_alloc_max, opt_prof_recent_alloc_max, ssize_t)
CTL_RO_NL_CGEN(config_prof, opt_prof_stats, opt_prof_stats, bool)
CTL_RO_NL_CGEN(
    config_prof, opt_prof_sys_thread_name, opt_prof_sys_thread_name, bool)
CTL_RO_NL_CGEN(config_prof, opt_prof_time_res,
    prof_time_res_mode_names[opt_prof_time_res], const char *)
CTL_RO_NL_CGEN(
    config_uaf_detection, opt_lg_san_uaf_align, opt_lg_san_uaf_align, ssize_t)
CTL_RO_NL_GEN(opt_zero_realloc,
    zero_realloc_mode_names[opt_zero_realloc_action], const char *)
CTL_RO_NL_GEN(
    opt_disable_large_size_classes, opt_disable_large_size_classes, bool)

/* malloc_conf options */
CTL_RO_NL_CGEN(opt_malloc_conf_symlink, opt_malloc_conf_symlink,
    opt_malloc_conf_symlink, const char *)
CTL_RO_NL_CGEN(opt_malloc_conf_env_var, opt_malloc_conf_env_var,
    opt_malloc_conf_env_var, const char *)
CTL_RO_NL_CGEN(
    je_malloc_conf, opt_malloc_conf_global_var, je_malloc_conf, const char *)

/******************************************************************************/
/* thread.* handlers. */

static int
thread_arena_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	arena_t *oldarena;
	unsigned newind, oldind;

	oldarena = arena_choose(tsd, NULL);
	if (oldarena == NULL) {
		return EAGAIN;
	}
	newind = oldind = arena_ind_get(oldarena);
	int ret = ctl_write(&newind, sizeof(newind), newp, newlen);
	if (ret != 0) {
		return ret;
	}
	ret = ctl_read(oldp, oldlenp, &oldind, sizeof(oldind));
	if (ret != 0) {
		return ret;
	}

	if (newind == oldind) {
		return 0;
	}

	if (newind >= narenas_total_get()) {
		/* New arena index is out of range. */
		return EFAULT;
	}

	if (have_percpu_arena && PERCPU_ARENA_ENABLED(opt_percpu_arena)) {
		if (newind < percpu_arena_ind_limit()) {
			/*
			 * Setting thread.arena to an arena in the auto range
			 * means "resume automatic per-CPU selection" rather than
			 * pinning to a specific per-CPU arena. This lets a caller
			 * that temporarily switched to a manually managed arena
			 * (e.g. a scoped guard) hand the thread back to per-CPU
			 * management. It is otherwise impossible: a thread bound
			 * to a manual arena is never reclaimed by percpu (see
			 * arena_choose_impl), so without this it would stay
			 * pinned forever.
			 */
			percpu_arena_update(tsd, percpu_arena_choose());
			return 0;
		}
	}

	/* Initialize arena if necessary. */
	arena_t *newarena = arena_get(tsd_tsdn(tsd), newind, true);
	if (newarena == NULL) {
		return EAGAIN;
	}
	thread_migrate_arena(tsd, oldarena, newarena);

	return 0;
}

CTL_RO_NL_GEN(thread_allocated, tsd_thread_allocated_get(tsd), uint64_t)
CTL_RO_NL_GEN(thread_allocatedp, tsd_thread_allocatedp_get(tsd), uint64_t *)

static int
thread_tcache_ncached_max_read_sizeclass_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	size_t bin_size = 0;

	/* Read the bin size from newp. */
	int ret = ctl_assured_write(&bin_size, sizeof(bin_size), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	cache_bin_sz_t ncached_max = 0;
	if (tcache_bin_ncached_max_read(tsd, bin_size, &ncached_max)) {
		return EINVAL;
	}
	size_t result = (size_t)ncached_max;
	return ctl_read(oldp, oldlenp, &result, sizeof(result));
}

static int
thread_tcache_ncached_max_write_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}
	if (newp == NULL) {
		return 0;
	}
	if (!tcache_available(tsd)) {
		return ENOENT;
	}

	char *settings = NULL;
	ret = ctl_write(&settings, sizeof(settings), newp, newlen);
	if (ret != 0) {
		return ret;
	}
	if (settings == NULL) {
		return EINVAL;
	}
	/* Get the length of the setting string safely. */
	char *end = (char *)memchr(
	    settings, '\0', CTL_MULTI_SETTING_MAX_LEN);
	if (end == NULL) {
		return EINVAL;
	}
	/*
	 * Exclude the last '\0' for len since it is not handled by
	 * multi_setting_parse_next.
	 */
	size_t len = (uintptr_t)end - (uintptr_t)settings;
	if (len == 0) {
		return 0;
	}

	return tcache_bins_ncached_max_write(tsd, settings, len) ? EINVAL : 0;
}

CTL_RO_NL_GEN(thread_deallocated, tsd_thread_deallocated_get(tsd), uint64_t)
CTL_RO_NL_GEN(thread_deallocatedp, tsd_thread_deallocatedp_get(tsd), uint64_t *)

static int
thread_tcache_enabled_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	bool oldval = tcache_enabled_get(tsd);

	bool newval = false;
	int ret = ctl_write(&newval, sizeof(newval), newp, newlen);
	/*
	 * A dying thread's TSD is never cleaned up again, and hooks run with
	 * arena locks held; refuse to (de)allocate the tcache in either case.
	 */
	if (ret == 0 && newp != NULL && newval != oldval
	    && tsd_reentrancy_level_get(tsd) > 0) {
		ret = EFAULT;
	}
	if (ret == 0 && newp != NULL) {
		tcache_enabled_set(tsd, newval);
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	}
	return ret;
}

static int
thread_tcache_max_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	size_t oldval;

	/*
	 * TSD always contains a tcache_t, but tcache->tcache_slow is only set
	 * by tcache_init(). A thread starting with tcache:false skips that
	 * initialization. Its embedded TSD settings are still initialized,
	 * so read them directly.
	 */
	oldval = tcache_max_get(tsd_tcache_slowp_get(tsd));
	int ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret != 0) {
		return ret;
	}

	size_t new_tcache_max = oldval;
	ret = ctl_write(&new_tcache_max, sizeof(new_tcache_max), newp, newlen);
	if (ret != 0) {
		return ret;
	}
	if (newp != NULL) {
		if (new_tcache_max > TCACHE_MAXCLASS_LIMIT) {
			new_tcache_max = TCACHE_MAXCLASS_LIMIT;
		}
		new_tcache_max = sz_s2u(new_tcache_max);
		if (new_tcache_max != oldval) {
			thread_tcache_max_set(tsd, new_tcache_max);
		}
	}

	return 0;
}

static int
thread_tcache_flush_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (!tcache_available(tsd)) {
		return EFAULT;
	}

	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0) {
		tcache_flush(tsd);
	}
	return ret;
}

static int
thread_peak_read_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_stats) {
		return ENOENT;
	}
	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		peak_event_update(tsd);
		uint64_t result = peak_event_max(tsd);
		ret = ctl_read(oldp, oldlenp, &result, sizeof(result));
	}
	return ret;
}

static int
thread_peak_reset_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_stats) {
		return ENOENT;
	}
	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0) {
		peak_event_zero(tsd);
	}
	return ret;
}

static int
thread_prof_name_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	int ret = ctl_read_xor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0 && newp != NULL) {
		const char *newval = NULL;
		ret = ctl_write(&newval, sizeof(newval), newp, newlen);
		if (ret == 0) {
			if (newval == NULL) {
				ret = EINVAL;
			} else {
				ret = prof_thread_name_set(tsd, newval);
			}
		}
	} else if (ret == 0) {
		const char *oldname = prof_thread_name_get(tsd);
		ret = ctl_read(oldp, oldlenp, &oldname, sizeof(oldname));
	}
	return ret;
}

static int
thread_prof_active_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof) {
		return ENOENT;
	}

	bool oldval = opt_prof ? prof_thread_active_get(tsd) : false;
	int  ret = 0;
	if (newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			bool newval;
			ret = ctl_write(&newval, sizeof(newval), newp, newlen);
			if (ret == 0 && prof_thread_active_set(tsd, newval)) {
				ret = EAGAIN;
			}
		}
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	}
	return ret;
}

/*
 * Purges the shard as much as possible, notifying the background thread that
 * drives the HPA pages the flush left dirty.
 */
static void
ctl_pa_shard_purge(tsdn_t *tsdn, pa_shard_t *shard) {
	pa_deferred_work_t deferred_work_generated = pa_shard_flush(
	    tsdn, shard, /* all */ true);
	if (deferred_work_generated) {
		pa_shard_handle_deferred_work(
		    tsdn, shard, deferred_work_generated);
	}
}

static int
thread_idle_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret != 0) {
		return ret;
	}

	if (tcache_available(tsd)) {
		tcache_flush(tsd);
	}
	/*
	 * This heuristic is perhaps not the most well-considered.  But it
	 * matches the only idling policy we have experience with in the status
	 * quo.  Over time we should investigate more principled approaches.
	 */
	if (opt_narenas > ncpus * 2) {
		arena_t *arena = arena_choose(tsd, NULL);
		if (arena != NULL) {
			ctl_pa_shard_purge(tsd_tsdn(tsd), &arena->pa_shard);
		}
		/*
		 * The missing arena case is not actually an error; a thread
		 * might be idle before it associates itself to one.  This is
		 * unusual, but not wrong.
		 */
	}

	return 0;
}

/******************************************************************************/
/* tcache.* handlers. */

static int
tcache_create_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned tcache_ind;

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_verify_read(oldp, oldlenp, sizeof(tcache_ind));
	}
	if (ret == 0) {
		if (tcaches_create(tsd, b0get(), &tcache_ind)) {
			ret = EFAULT;
		} else {
			ret = ctl_read(oldp, oldlenp, &tcache_ind,
			    sizeof(tcache_ind));
		}
	}
	return ret;
}

static int
tcache_flush_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned tcache_ind;

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	ret = ctl_assured_write(&tcache_ind, sizeof(tcache_ind), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	tcaches_flush(tsd, tcache_ind);
	return 0;
}

static int
tcache_destroy_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned tcache_ind;

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	ret = ctl_assured_write(&tcache_ind, sizeof(tcache_ind), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	tcaches_destroy(tsd, tcache_ind);
	return 0;
}

/******************************************************************************/
/* arena.<i>.* handlers. */

static int
arena_i_initialized_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	tsdn_t  *tsdn = tsd_tsdn(tsd);
	unsigned arena_ind = 0;
	bool     initialized;

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	}
	if (ret == 0) {
		malloc_mutex_lock(tsdn, &ctl_mtx);
		initialized = arenas_i(arena_ind)->initialized;
		malloc_mutex_unlock(tsdn, &ctl_mtx);

		ret = ctl_read(oldp, oldlenp, &initialized, sizeof(initialized));
	}
	return ret;
}

static void
arena_i_decay(tsdn_t *tsdn, unsigned arena_ind, bool all) {
	malloc_mutex_lock(tsdn, &ctl_mtx);
	unsigned narenas = ctl_narenas_get(tsdn);

	/*
	 * Access via index narenas is deprecated, and scheduled for
	 * removal in 6.0.0.
	 */
	bool decay_all = ctl_arena_ind_is_all(arena_ind, narenas);
	unsigned count = decay_all ? narenas : 1;
	VARIABLE_ARRAY_UNSAFE(arena_t *, tarenas, count);

	if (decay_all) {
		for (unsigned i = 0; i < narenas; i++) {
			tarenas[i] = arena_get(tsdn, i, false);
		}
	} else {
		assert(arena_ind < narenas);
		tarenas[0] = arena_get(tsdn, arena_ind, false);
	}
	malloc_mutex_unlock(tsdn, &ctl_mtx);

	for (unsigned i = 0; i < count; i++) {
		if (tarenas[i] != NULL) {
			if (all) {
				ctl_pa_shard_purge(tsdn, &tarenas[i]->pa_shard);
			} else {
				pa_shard_do_deferred_work(
				    tsdn, &tarenas[i]->pa_shard, false);
			}
		}
	}
	/*
	 * An arena's purge leaves alone the HPA shard sets, which other arenas
	 * share; purging all arenas flushes them as it does arenas' own shards.
	 */
	if (decay_all && all
	    && hpa_shard_sets_flush(tsdn, &hpa_shard_sets_global)) {
		pa_wake_bg_on_hpa_sets_deferred(tsdn);
	}
}

static int
arena_i_decay_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind = 0;

	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	}
	if (ret == 0) {
		arena_i_decay(tsd_tsdn(tsd), arena_ind, false);
	}
	return ret;
}

static int
arena_i_purge_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind = 0;

	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	}
	if (ret == 0) {
		arena_i_decay(tsd_tsdn(tsd), arena_ind, true);
	}
	return ret;
}

static int
arena_i_reset_destroy_helper(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen, unsigned *arena_ind,
    arena_t **arena) {
	int ret = ctl_neither_read_nor_write(oldp, oldlenp, newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(arena_ind, mib, 1);
	}
	if (ret == 0) {
		*arena = arena_get(tsd_tsdn(tsd), *arena_ind, false);
		if (*arena == NULL || arena_is_auto(*arena)) {
			ret = EFAULT;
		}
	}
	return ret;
}

static int
arena_i_reset_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	int      ret;
	unsigned arena_ind;
	arena_t *arena;

	ret = arena_i_reset_destroy_helper(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, &arena_ind, &arena);
	if (ret != 0) {
		return ret;
	}

	background_thread_arena_reset_begin(tsd, arena_ind);
	arena_reset(tsd, arena);
	background_thread_arena_reset_finish(tsd, arena_ind);

	return ret;
}

static int
arena_i_destroy_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	int          ret;
	unsigned     arena_ind;
	arena_t     *arena;
	ctl_arena_t *ctl_darena, *ctl_arena;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	ret = arena_i_reset_destroy_helper(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, &arena_ind, &arena);
	if (ret != 0) {
		goto label_return;
	}

	if (arena_nthreads_get(arena, false) != 0
	    || arena_nthreads_get(arena, true) != 0) {
		ret = EFAULT;
		goto label_return;
	}

	background_thread_arena_reset_begin(tsd, arena_ind);
	/* Merge stats after resetting and purging arena. */
	arena_reset(tsd, arena);
	pa_shard_flush(tsd_tsdn(tsd), &arena->pa_shard, true);
	ctl_darena = arenas_i(MALLCTL_ARENAS_DESTROYED);
	ctl_darena->initialized = true;
	ctl_arena_refresh(tsd_tsdn(tsd), arena, ctl_darena, arena_ind, true);
	/* Destroy arena. */
	arena_destroy(tsd, arena);
	ctl_arena = arenas_i(arena_ind);
	ctl_arena->initialized = false;
	/* Record arena index for later recycling via arenas.create. */
	ql_elm_new(ctl_arena, destroyed_link);
	ql_tail_insert(&ctl_arenas->destroyed, ctl_arena, destroyed_link);
	background_thread_arena_reset_finish(tsd, arena_ind);

	assert(ret == 0);
label_return:
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);

	return ret;
}

static int
arena_i_dss_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	const char *dss = NULL;
	unsigned    arena_ind = 0;
	dss_prec_t  dss_prec = dss_prec_limit;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	int ret = ctl_write(&dss, sizeof(dss), newp, newlen);
	if (ret != 0) {
		goto label_return;
	}
	ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	if (ret != 0) {
		goto label_return;
	}

	if (dss != NULL) {
		int  i;
		bool match = false;

		for (i = 0; i < dss_prec_limit; i++) {
			if (strcmp(dss_prec_names[i], dss) == 0) {
				dss_prec = i;
				match = true;
				break;
			}
		}

		if (!match) {
			ret = EINVAL;
			goto label_return;
		}
	}

	/*
	 * Access via index narenas is deprecated, and scheduled for removal in
	 * 6.0.0.
	 */
	dss_prec_t dss_prec_old = dss_prec_limit;
	unsigned narenas = ctl_narenas_get(tsd_tsdn(tsd));
	if (ctl_arena_ind_is_all(arena_ind, narenas)) {
		if (dss_prec != dss_prec_limit
		    && extent_dss_prec_set(dss_prec)) {
			ret = EFAULT;
			goto label_return;
		}
		dss_prec_old = extent_dss_prec_get();
	} else {
		arena_t *arena = arena_get(tsd_tsdn(tsd), arena_ind, false);
		if (arena == NULL
		    || (dss_prec != dss_prec_limit
		        && arena_dss_prec_set(arena, dss_prec))) {
			ret = EFAULT;
			goto label_return;
		}
		dss_prec_old = arena_dss_prec_get(arena);
	}

	dss = dss_prec_names[dss_prec_old];
	ret = ctl_read(oldp, oldlenp, &dss, sizeof(dss));
label_return:
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
arena_i_oversize_threshold_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind;
	int ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	if (ret != 0) {
		return ret;
	}

	arena_t *arena = arena_get(tsd_tsdn(tsd), arena_ind, false);
	if (arena == NULL) {
		return EFAULT;
	}

	size_t oldval = atomic_load_zu(
	    &arena->pa_shard.pac.oversize_threshold, ATOMIC_RELAXED);
	ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret != 0 || newp == NULL) {
		return ret;
	}

	size_t newval;
	ret = ctl_write(&newval, sizeof(newval), newp, newlen);
	if (ret == 0) {
		atomic_store_zu(&arena->pa_shard.pac.oversize_threshold, newval,
		    ATOMIC_RELAXED);
	}
	return ret;
}

static int
arena_i_decay_ms_ctl_impl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen, bool dirty) {
	unsigned arena_ind;
	int ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	if (ret != 0) {
		return ret;
	}

	arena_t *arena = arena_get(tsd_tsdn(tsd), arena_ind, false);
	if (arena == NULL) {
		return EFAULT;
	}

	extent_state_t state = dirty ? extent_state_dirty : extent_state_muzzy;
	ssize_t oldval = pa_decay_ms_get(&arena->pa_shard, state);
	ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret != 0 || newp == NULL) {
		return ret;
	}

	ssize_t newval;
	ret = ctl_write(&newval, sizeof(newval), newp, newlen);
	if (ret == 0 && pa_decay_ms_set(tsd_tsdn(tsd), &arena->pa_shard,
	    state, newval)) {
		ret = EFAULT;
	}
	return ret;
}

static int
arena_i_dirty_decay_ms_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	return arena_i_decay_ms_ctl_impl(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, true);
}

static int
arena_i_muzzy_decay_ms_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	return arena_i_decay_ms_ctl_impl(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, false);
}

static int
arena_i_extent_hooks_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind;
	arena_t *arena;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	int ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	if (ret == 0 && arena_ind >= narenas_total_get()) {
		ret = EFAULT;
	}
	if (ret == 0) {
		extent_hooks_t *old_extent_hooks;
		arena = arena_get(tsd_tsdn(tsd), arena_ind, false);
		if (arena == NULL) {
			if (arena_ind >= narenas_auto) {
				ret = EFAULT;
			} else {
				old_extent_hooks =
				    (extent_hooks_t *)&ehooks_default_extent_hooks;
				ret = ctl_read(oldp, oldlenp, &old_extent_hooks,
				    sizeof(extent_hooks_t *));
			}
			if (ret == 0 && newp != NULL) {
				/* Initialize a new arena as a side effect. */
				extent_hooks_t *new_extent_hooks
				    JEMALLOC_CC_SILENCE_INIT(NULL);
				ret = ctl_write(&new_extent_hooks,
				    sizeof(extent_hooks_t *), newp, newlen);
				if (ret == 0) {
					arena_config_t config = arena_config_default;
					config.extent_hooks = new_extent_hooks;

					arena = arena_init(
					    tsd_tsdn(tsd), arena_ind, &config);
					if (arena == NULL) {
						ret = EFAULT;
					}
				}
			}
		} else {
			if (newp != NULL) {
				extent_hooks_t *new_extent_hooks
				    JEMALLOC_CC_SILENCE_INIT(NULL);
				ret = ctl_write(&new_extent_hooks,
				    sizeof(extent_hooks_t *), newp, newlen);
				if (ret == 0) {
					old_extent_hooks = arena_set_extent_hooks(
					    tsd, arena, new_extent_hooks);
					ret = ctl_read(oldp, oldlenp,
					    &old_extent_hooks,
					    sizeof(extent_hooks_t *));
				}
			} else {
				old_extent_hooks = ehooks_get_extent_hooks_ptr(
				    arena_get_ehooks(arena));
				ret = ctl_read(oldp, oldlenp, &old_extent_hooks,
				    sizeof(extent_hooks_t *));
			}
		}
	}
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
arena_i_retain_grow_limit_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind;

	if (!opt_retain) {
		/* Only relevant when retain is enabled. */
		return ENOENT;
	}

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	int ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	arena_t *arena = NULL;
	if (ret == 0) {
		arena = arena_ind < narenas_total_get() ?
		    arena_get(tsd_tsdn(tsd), arena_ind, false) : NULL;
		if (arena == NULL) {
			ret = EFAULT;
		}
	}

	size_t old_limit;
	size_t new_limit;
	if (ret == 0) {
		ret = ctl_write(&new_limit, sizeof(new_limit), newp, newlen);
	}
	if (ret == 0) {
		bool err = arena_retain_grow_limit_get_set(
		    tsd, arena, &old_limit, newp != NULL ? &new_limit : NULL);
		ret = err ? EFAULT : 0;
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &old_limit, sizeof(old_limit));
	}

	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

/*
 * When writing, newp should point to a char array storing the name to be set.
 * A name longer than ARENA_NAME_LEN will be arbitrarily cut. When reading,
 * oldp should point to a char array whose length is no shorter than
 * ARENA_NAME_LEN or the length of the name when it was set.
 */
static int
arena_i_name_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	unsigned arena_ind;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	int ret = ctl_mib_unsigned(&arena_ind, mib, 1);
	if (ret != 0) {
		goto label_return;
	}
	unsigned narenas = ctl_narenas_get(tsd_tsdn(tsd));
	if (ctl_arena_ind_is_all(arena_ind, narenas) || arena_ind > narenas) {
		ret = EINVAL;
		goto label_return;
	}

	arena_t *arena = arena_get(tsd_tsdn(tsd), arena_ind, false);
	if (arena == NULL) {
		ret = EFAULT;
		goto label_return;
	}

	if (oldp != NULL && oldlenp != NULL) {
		/*
		 * Read the arena name.  When reading, the input oldp should
		 * point to an array with a length no shorter than
		 * ARENA_NAME_LEN or the length when it was set.
		 */
		if (*oldlenp != sizeof(char *)) {
			ret = EINVAL;
			goto label_return;
		}
		char *old_name = *(char **)oldp;
		arena_name_get(arena, old_name);
	}

	char *new_name = NULL;
	ret = ctl_write(&new_name, sizeof(new_name), newp, newlen);
	if (ret != 0) {
		goto label_return;
	}
	if (newp != NULL) {
		if (new_name == NULL) {
			ret = EINVAL;
			goto label_return;
		}
		/* Write the arena name. */
		arena_name_set(arena, new_name);
	}

label_return:
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static const ctl_named_node_t *
arena_i_index(tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	const ctl_named_node_t *ret;

	malloc_mutex_lock(tsdn, &ctl_mtx);
	switch (i) {
	case MALLCTL_ARENAS_ALL:
	case MALLCTL_ARENAS_DESTROYED:
		break;
	default:
		if (i > ctl_narenas_get(tsdn)) {
			ret = NULL;
			goto label_return;
		}
		break;
	}

	ret = super_arena_i_node;
label_return:
	malloc_mutex_unlock(tsdn, &ctl_mtx);
	return ret;
}

/******************************************************************************/
/* arenas.* handlers. */

static int
arenas_narenas_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		unsigned narenas = ctl_narenas_get(tsd_tsdn(tsd));
		ret = ctl_read(oldp, oldlenp, &narenas, sizeof(narenas));
	}
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
arenas_decay_ms_ctl_impl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen, bool dirty) {
	ssize_t oldval = dirty ? arena_dirty_decay_ms_default_get()
	                       : arena_muzzy_decay_ms_default_get();
	int ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	if (ret == 0 && newp != NULL) {
		ssize_t newval;
		ret = ctl_write(&newval, sizeof(newval), newp, newlen);
		if (ret == 0
		    && (dirty ? arena_dirty_decay_ms_default_set(newval)
		              : arena_muzzy_decay_ms_default_set(newval))) {
			ret = EFAULT;
		}
	}
	return ret;
}

static int
arenas_dirty_decay_ms_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	return arenas_decay_ms_ctl_impl(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, true);
}

static int
arenas_muzzy_decay_ms_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	return arenas_decay_ms_ctl_impl(
	    tsd, mib, miblen, oldp, oldlenp, newp, newlen, false);
}

CTL_RO_NL_GEN(arenas_quantum, QUANTUM, size_t)
CTL_RO_NL_GEN(arenas_page, PAGE, size_t)
CTL_RO_NL_GEN(arenas_hugepage, HUGEPAGE, size_t)
CTL_RO_NL_GEN(arenas_tcache_max, global_do_not_change_tcache_maxclass, size_t)
CTL_RO_NL_GEN(arenas_nbins, SC_NBINS, unsigned)
CTL_RO_NL_GEN(arenas_nhbins, global_do_not_change_tcache_nbins, unsigned)
CTL_RO_NL_GEN(arenas_bin_i_size, bin_infos[mib[2]].reg_size, size_t)
CTL_RO_NL_GEN(arenas_bin_i_nregs, bin_infos[mib[2]].nregs, uint32_t)
CTL_RO_NL_GEN(arenas_bin_i_slab_size, bin_infos[mib[2]].slab_size, size_t)
CTL_RO_NL_GEN(arenas_bin_i_nshards, bin_infos[mib[2]].n_shards, uint32_t)
static const ctl_named_node_t *
arenas_bin_i_index(tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	if (i >= SC_NBINS) {
		return NULL;
	}
	return super_arenas_bin_i_node;
}

CTL_RO_NL_GEN(arenas_nlextents, SC_NSIZES - SC_NBINS, unsigned)
CTL_RO_NL_GEN(arenas_lextent_i_size,
    sz_index2size_unsafe(SC_NBINS + (szind_t)mib[2]), size_t)
static const ctl_named_node_t *
arenas_lextent_i_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	if (i >= SC_NSIZES - SC_NBINS) {
		return NULL;
	}
	return super_arenas_lextent_i_node;
}

static int
ctl_arena_create(tsd_t *tsd, void *oldp, size_t *oldlenp,
    const arena_config_t *config) {
	unsigned arena_ind = ctl_arena_init(tsd, config);
	if (arena_ind == UINT_MAX) {
		return EAGAIN;
	}
	return ctl_read(oldp, oldlenp, &arena_ind, sizeof(arena_ind));
}

static int
arenas_create_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	int ret = ctl_verify_read(oldp, oldlenp, sizeof(unsigned));
	arena_config_t config = arena_config_default;
	if (ret == 0) {
		ret = ctl_write(&config.extent_hooks,
		    sizeof(extent_hooks_t *), newp, newlen);
	}

	if (ret == 0) {
		ret = ctl_arena_create(tsd, oldp, oldlenp, &config);
	}
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
experimental_arenas_create_ext_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	arena_config_t config = arena_config_default;
	int ret = ctl_verify_read(oldp, oldlenp, sizeof(unsigned));
	if (ret == 0) {
		ret = ctl_write(&config, sizeof(config), newp, newlen);
	}

	if (ret == 0) {
		ret = ctl_arena_create(tsd, oldp, oldlenp, &config);
	}
	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
arenas_lookup_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	void *ptr = NULL;

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);

	int ret = ctl_write(&ptr, sizeof(ptr), newp, newlen);
	emap_full_alloc_ctx_t alloc_ctx;
	if (ret == 0) {
		bool ptr_not_present = emap_full_alloc_ctx_try_lookup(
		    tsd_tsdn(tsd), &arena_emap_global, ptr, &alloc_ctx);
		if (ptr_not_present || alloc_ctx.edata == NULL) {
			ret = EINVAL;
		}
	}

	arena_t *arena = NULL;
	if (ret == 0) {
		arena = arena_get_from_edata(alloc_ctx.edata);
		if (arena == NULL) {
			ret = EINVAL;
		}
	}

	if (ret == 0) {
		unsigned arena_ind = arena_ind_get(arena);
		ret = ctl_read(oldp, oldlenp, &arena_ind, sizeof(arena_ind));
	}

	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

/******************************************************************************/
/* prof.* and experimental.hooks.* handlers. */

static int
prof_thread_active_init_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof) {
		return ENOENT;
	}

	bool oldval = false;
	int  ret = 0;
	if (newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			bool newval;
			ret = ctl_write(&newval, sizeof(newval), newp, newlen);
			if (ret == 0) {
				oldval = prof_thread_active_init_set(
				    tsd_tsdn(tsd), newval);
			}
		}
	} else {
		oldval = opt_prof ? prof_thread_active_init_get(tsd_tsdn(tsd))
		                  : false;
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	}
	return ret;
}

static int
prof_active_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof) {
		return ENOENT;
	}

	bool oldval = false;
	int  ret = 0;
	if (newp != NULL) {
		bool val;
		ret = ctl_write(&val, sizeof(val), newp, newlen);
		if (ret == 0) {
			if (!opt_prof) {
				if (val) {
					ret = ENOENT;
				} else {
					/* No change needed (already off). */
					oldval = false;
				}
			} else {
				oldval = prof_active_set(tsd_tsdn(tsd), val);
			}
		}
	} else {
		oldval = opt_prof ? prof_active_get(tsd_tsdn(tsd)) : false;
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	}
	return ret;
}

static int
prof_dump_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	const char *filename = NULL;

	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	ret = ctl_write(&filename, sizeof(filename), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	return prof_mdump(tsd, filename) ? EFAULT : 0;
}

static int
prof_gdump_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof) {
		return ENOENT;
	}

	bool oldval = false;
	int  ret = 0;
	if (newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			bool newval;
			ret = ctl_write(&newval, sizeof(newval), newp, newlen);
			if (ret == 0) {
				oldval = prof_gdump_set(tsd_tsdn(tsd), newval);
			}
		}
	} else {
		oldval = opt_prof ? prof_gdump_get(tsd_tsdn(tsd)) : false;
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &oldval, sizeof(oldval));
	}
	return ret;
}

static int
prof_prefix_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	const char *prefix = NULL;

	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	malloc_mutex_lock(tsd_tsdn(tsd), &ctl_mtx);
	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret == 0) {
		ret = ctl_write(&prefix, sizeof(prefix), newp, newlen);
	}
	if (ret == 0) {
		ret = prof_prefix_set(tsd_tsdn(tsd), prefix) ? EFAULT : 0;
	}

	malloc_mutex_unlock(tsd_tsdn(tsd), &ctl_mtx);
	return ret;
}

static int
prof_reset_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	size_t lg_sample = lg_prof_sample;

	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	ret = ctl_write(&lg_sample, sizeof(lg_sample), newp, newlen);
	if (ret != 0) {
		return ret;
	}
	if (lg_sample >= (sizeof(uint64_t) << 3)) {
		lg_sample = (sizeof(uint64_t) << 3) - 1;
	}

	prof_reset(tsd, lg_sample);
	return 0;
}

CTL_RO_NL_CGEN(config_prof, prof_interval, prof_interval, uint64_t)
CTL_RO_NL_CGEN(config_prof && config_stats, experimental_prof_nmissed,
    prof_sample_nmissed_get(), size_t)
CTL_RO_NL_CGEN(config_prof && config_stats, experimental_prof_bytes_missed,
    prof_sample_bytes_missed_get(), size_t)
CTL_RO_NL_CGEN(config_prof, lg_prof_sample, lg_prof_sample, size_t)

static int
prof_log_start_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	const char *filename = NULL;

	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	ret = ctl_write(&filename, sizeof(filename), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	return prof_log_start(tsd_tsdn(tsd), filename) ? EFAULT : 0;
}

static int
prof_log_stop_ctl(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_prof || !opt_prof) {
		return ENOENT;
	}

	if (prof_log_stop(tsd_tsdn(tsd))) {
		return EFAULT;
	}

	return 0;
}

static int
experimental_hooks_prof_backtrace_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (oldp == NULL && newp == NULL) {
		return EINVAL;
	}

	int ret = 0;
	if (oldp != NULL) {
		prof_backtrace_hook_t old_hook = prof_backtrace_hook_get();
		ret = ctl_read(oldp, oldlenp, &old_hook, sizeof(old_hook));
	}

	prof_backtrace_hook_t new_hook = NULL;
	if (ret == 0 && newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			ret = ctl_write(&new_hook, sizeof(new_hook), newp,
			    newlen);
		}
	}
	if (ret == 0 && newp != NULL) {
		if (new_hook == NULL) {
			ret = EINVAL;
		} else {
			prof_backtrace_hook_set(new_hook);
		}
	}

	return ret;
}

static int
experimental_hooks_prof_dump_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (oldp == NULL && newp == NULL) {
		return EINVAL;
	}

	int ret = 0;
	if (oldp != NULL) {
		prof_dump_hook_t old_hook = prof_dump_hook_get();
		ret = ctl_read(oldp, oldlenp, &old_hook, sizeof(old_hook));
	}

	prof_dump_hook_t new_hook = NULL;
	if (ret == 0 && newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			ret = ctl_write(&new_hook, sizeof(new_hook), newp,
			    newlen);
		}
	}
	if (ret == 0 && newp != NULL) {
		prof_dump_hook_set(new_hook);
	}

	return ret;
}

static int
experimental_hooks_prof_sample_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (oldp == NULL && newp == NULL) {
		return EINVAL;
	}

	int ret = 0;
	if (oldp != NULL) {
		prof_sample_hook_t old_hook = prof_sample_hook_get();
		ret = ctl_read(oldp, oldlenp, &old_hook, sizeof(old_hook));
	}

	prof_sample_hook_t new_hook = NULL;
	if (ret == 0 && newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			ret = ctl_write(&new_hook, sizeof(new_hook), newp,
			    newlen);
		}
	}
	if (ret == 0 && newp != NULL) {
		prof_sample_hook_set(new_hook);
	}

	return ret;
}

static int
experimental_hooks_prof_sample_free_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (oldp == NULL && newp == NULL) {
		return EINVAL;
	}

	int ret = 0;
	if (oldp != NULL) {
		prof_sample_free_hook_t old_hook = prof_sample_free_hook_get();
		ret = ctl_read(oldp, oldlenp, &old_hook, sizeof(old_hook));
	}

	prof_sample_free_hook_t new_hook = NULL;
	if (ret == 0 && newp != NULL) {
		if (!opt_prof) {
			ret = ENOENT;
		} else {
			ret = ctl_write(&new_hook, sizeof(new_hook), newp,
			    newlen);
		}
	}
	if (ret == 0 && newp != NULL) {
		prof_sample_free_hook_set(new_hook);
	}

	return ret;
}

static int
experimental_hooks_thread_event_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	user_hook_object_t t_new = {NULL, 0, false};

	int ret = ctl_assured_write(&t_new, sizeof(t_new), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	return te_register_user_handler(tsd_tsdn(tsd), &t_new);
}

/******************************************************************************/
/* stats.* handlers (+ index callbacks and experimental/prof.stats tail). */

CTL_RO_CGEN(config_stats, stats_allocated, ctl_stats->allocated, size_t)
CTL_RO_CGEN(config_stats, stats_active, ctl_stats->active, size_t)
CTL_RO_CGEN(config_stats, stats_metadata, ctl_stats->metadata, size_t)
CTL_RO_CGEN(
    config_stats, stats_metadata_edata, ctl_stats->metadata_edata, size_t)
CTL_RO_CGEN(
    config_stats, stats_metadata_rtree, ctl_stats->metadata_rtree, size_t)
CTL_RO_CGEN(config_stats, stats_metadata_thp, ctl_stats->metadata_thp, size_t)
CTL_RO_CGEN(config_stats, stats_resident, ctl_stats->resident, size_t)
CTL_RO_CGEN(config_stats, stats_mapped, ctl_stats->mapped, size_t)
CTL_RO_CGEN(config_stats, stats_retained, ctl_stats->retained, size_t)
CTL_RO_CGEN(config_stats, stats_pinned, ctl_stats->pinned, size_t)

CTL_RO_CGEN(config_stats, stats_background_thread_num_threads,
    ctl_stats->background_thread.num_threads, size_t)
CTL_RO_CGEN(config_stats, stats_background_thread_num_runs,
    ctl_stats->background_thread.num_runs, uint64_t)
CTL_RO_CGEN(config_stats, stats_background_thread_run_interval,
    nstime_ns(&ctl_stats->background_thread.run_interval), uint64_t)

CTL_RO_CGEN(config_stats, stats_zero_reallocs,
    atomic_load_zu(&zero_realloc_count, ATOMIC_RELAXED), size_t)

/*
 * approximate_stats.active returns a result that is informative itself,
 * but the returned value SHOULD NOT be compared against other stats retrieved.
 * For instance, approximate_stats.active should not be compared against
 * any stats, e.g., stats.active or stats.resident, because there is no
 * guarantee in the comparison results.  Results returned by stats.*, on the
 * other hand, provides such guarantees, i.e., stats.active <= stats.resident,
 * as long as epoch is called right before the queries.
 */

static int
approximate_stats_active_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		tsdn_t  *tsdn = tsd_tsdn(tsd);
		unsigned n = narenas_total_get();

		size_t approximate_nactive = 0;
		for (unsigned i = 0; i < n; i++) {
			arena_t *arena = arena_get(tsdn, i, false);
			if (!arena) {
				continue;
			}
			/* Accumulate nactive pages from each arena's pa_shard */
			approximate_nactive +=
			    pa_shard_nactive(&arena->pa_shard);
		}

		size_t approximate_active_bytes = approximate_nactive << LG_PAGE;
		ret = ctl_read(oldp, oldlenp, &approximate_active_bytes,
		    sizeof(approximate_active_bytes));
	}
	return ret;
}

CTL_RO_GEN(stats_arenas_i_dss, arenas_i(mib[2])->dss, const char *)
CTL_RO_GEN(
    stats_arenas_i_dirty_decay_ms, arenas_i(mib[2])->dirty_decay_ms, ssize_t)
CTL_RO_GEN(
    stats_arenas_i_muzzy_decay_ms, arenas_i(mib[2])->muzzy_decay_ms, ssize_t)
CTL_RO_GEN(stats_arenas_i_nthreads, arenas_i(mib[2])->nthreads, unsigned)
CTL_RO_GEN(stats_arenas_i_uptime,
    nstime_ns(&arenas_i(mib[2])->astats->astats.uptime), uint64_t)
CTL_RO_GEN(stats_arenas_i_pactive, arenas_i(mib[2])->pactive, size_t)
CTL_RO_GEN(stats_arenas_i_pdirty, arenas_i(mib[2])->pdirty, size_t)
CTL_RO_GEN(stats_arenas_i_pmuzzy, arenas_i(mib[2])->pmuzzy, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_mapped,
    arenas_i(mib[2])->astats->astats.mapped, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_retained,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats.retained, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_pinned,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats.pinned, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extent_avail,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.edata_avail, size_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_dirty_npurge,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_dirty.npurge),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_dirty_nmadvise,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_dirty.nmadvise),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_dirty_purged,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_dirty.purged),
    uint64_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_muzzy_npurge,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_muzzy.npurge),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_muzzy_nmadvise,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_muzzy.nmadvise),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_muzzy_purged,
    locked_read_u64_unsynchronized(&arenas_i(mib[2])
            ->astats->astats.pa_shard_stats.pac_stats.decay_muzzy.purged),
    uint64_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_base,
    arenas_i(mib[2])->astats->astats.base, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_internal,
    atomic_load_zu(&arenas_i(mib[2])->astats->astats.internal, ATOMIC_RELAXED),
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_metadata_edata,
    arenas_i(mib[2])->astats->astats.metadata_edata, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_metadata_rtree,
    arenas_i(mib[2])->astats->astats.metadata_rtree, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_metadata_thp,
    arenas_i(mib[2])->astats->astats.metadata_thp, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_tcache_bytes,
    arenas_i(mib[2])->astats->astats.tcache_bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_tcache_stashed_bytes,
    arenas_i(mib[2])->astats->astats.tcache_stashed_bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_resident,
    arenas_i(mib[2])->astats->astats.resident, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_abandoned_vm,
    atomic_load_zu(
        &arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats.abandoned_vm,
        ATOMIC_RELAXED),
    size_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_bytes,
    arenas_i(mib[2])->astats->hpastats.secstats.bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_hits,
    arenas_i(mib[2])->astats->hpastats.secstats.total.nhits, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_misses,
    arenas_i(mib[2])->astats->hpastats.secstats.total.nmisses, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_dalloc_flush,
    arenas_i(mib[2])->astats->hpastats.secstats.total.ndalloc_flush, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_dalloc_noflush,
    arenas_i(mib[2])->astats->hpastats.secstats.total.ndalloc_noflush, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_sec_overfills,
    arenas_i(mib[2])->astats->hpastats.secstats.total.noverfills, size_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_pac_sec_bytes,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats
	.pac_sec_stats.bytes,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_pac_sec_hits,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats
	.pac_sec_stats.total.nhits,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_pac_sec_misses,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats
	.pac_sec_stats.total.nmisses,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_pac_sec_dalloc_flush,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats
	.pac_sec_stats.total.ndalloc_flush,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_pac_sec_dalloc_noflush,
    arenas_i(mib[2])->astats->astats.pa_shard_stats.pac_stats
	.pac_sec_stats.total.ndalloc_noflush,
    size_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_small_allocated,
    arenas_i(mib[2])->astats->allocated_small, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_small_nmalloc,
    arenas_i(mib[2])->astats->nmalloc_small, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_small_ndalloc,
    arenas_i(mib[2])->astats->ndalloc_small, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_small_nrequests,
    arenas_i(mib[2])->astats->nrequests_small, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_small_nfills,
    arenas_i(mib[2])->astats->nfills_small, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_small_nflushes,
    arenas_i(mib[2])->astats->nflushes_small, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_large_allocated,
    arenas_i(mib[2])->astats->astats.allocated_large, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_large_nmalloc,
    arenas_i(mib[2])->astats->astats.nmalloc_large, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_large_ndalloc,
    arenas_i(mib[2])->astats->astats.ndalloc_large, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_large_nrequests,
    arenas_i(mib[2])->astats->astats.nrequests_large, uint64_t)
/*
 * Note: "nmalloc_large" here instead of "nfills" in the read.  This is
 * intentional (large has no batch fill).
 */
CTL_RO_CGEN(config_stats, stats_arenas_i_large_nfills,
    arenas_i(mib[2])->astats->astats.nmalloc_large, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_large_nflushes,
    arenas_i(mib[2])->astats->astats.nflushes_large, uint64_t)

/* Lock profiling related APIs below. */
#define RO_MUTEX_CTL_GEN(n, l)                                                 \
	CTL_RO_CGEN(config_stats, stats_##n##_num_ops, l.n_lock_ops, uint64_t) \
	CTL_RO_CGEN(                                                           \
	    config_stats, stats_##n##_num_wait, l.n_wait_times, uint64_t)      \
	CTL_RO_CGEN(config_stats, stats_##n##_num_spin_acq, l.n_spin_acquired, \
	    uint64_t)                                                          \
	CTL_RO_CGEN(config_stats, stats_##n##_num_owner_switch,                \
	    l.n_owner_switches, uint64_t)                                      \
	CTL_RO_CGEN(config_stats, stats_##n##_total_wait_time,                 \
	    nstime_ns(&l.tot_wait_time), uint64_t)                             \
	CTL_RO_CGEN(config_stats, stats_##n##_max_wait_time,                   \
	    nstime_ns(&l.max_wait_time), uint64_t)                             \
	CTL_RO_CGEN(                                                           \
	    config_stats, stats_##n##_max_num_thds, l.max_n_thds, uint32_t)

/* Global mutexes. */
#define OP(mtx)                                                                \
	RO_MUTEX_CTL_GEN(mutexes_##mtx,                                        \
	    ctl_stats->mutex_prof_data[global_prof_mutex_##mtx])
MUTEX_PROF_GLOBAL_MUTEXES
#undef OP

/* Per arena mutexes */
#define OP(mtx)                                                                \
	RO_MUTEX_CTL_GEN(arenas_i_mutexes_##mtx,                               \
	    arenas_i(mib[2])                                                   \
	        ->astats->astats.mutex_prof_data[arena_prof_mutex_##mtx])
MUTEX_PROF_ARENA_MUTEXES
#undef OP

/* tcache bin mutex */
RO_MUTEX_CTL_GEN(
    arenas_i_bins_j_mutex, arenas_i(mib[2])->astats->bstats[mib[4]].mutex_data)

/* HPA shard set and shard mutexes */
#define OP(mtx)                                                                \
	RO_MUTEX_CTL_GEN(hpa_shard_sets_i_mutexes_##mtx,                       \
	    ctl_hpa_shard_set(mib[2])                                          \
	        ->stats.mutex_prof_data[hpa_shard_prof_mutex_##mtx])
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
#define OP(mtx)                                                                \
	RO_MUTEX_CTL_GEN(hpa_shard_sets_i_shards_j_mutexes_##mtx,              \
	    ctl_hpa_shard(mib[2], mib[4])                                      \
	        ->stats.mutex_prof_data[hpa_shard_prof_mutex_##mtx])
MUTEX_PROF_HPA_SHARD_MUTEXES
#undef OP
#undef RO_MUTEX_CTL_GEN

/* Resets all mutex stats, including global, arena and bin mutexes. */
static int
stats_mutexes_reset_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (!config_stats) {
		return ENOENT;
	}

	tsdn_t *tsdn = tsd_tsdn(tsd);

#define MUTEX_PROF_RESET(mtx)                                                  \
	malloc_mutex_lock(tsdn, &mtx);                                         \
	malloc_mutex_prof_data_reset(tsdn, &mtx);                              \
	malloc_mutex_unlock(tsdn, &mtx);

	/* Global mutexes: ctl and prof. */
	MUTEX_PROF_RESET(ctl_mtx);
	if (have_background_thread) {
		MUTEX_PROF_RESET(background_thread_lock);
	}
	if (config_prof && opt_prof) {
		MUTEX_PROF_RESET(bt2gctx_mtx);
		MUTEX_PROF_RESET(tdatas_mtx);
		MUTEX_PROF_RESET(prof_dump_mtx);
		MUTEX_PROF_RESET(prof_recent_alloc_mtx);
		MUTEX_PROF_RESET(prof_recent_dump_mtx);
		MUTEX_PROF_RESET(prof_stats_mtx);
	}

	hpa_shard_sets_mtx_stats_reset(tsdn, &hpa_shard_sets_global);

	/* Per arena mutexes. */
	unsigned n = narenas_total_get();

	for (unsigned i = 0; i < n; i++) {
		arena_t *arena = arena_get(tsdn, i, false);
		if (!arena) {
			continue;
		}
		MUTEX_PROF_RESET(arena->large_mtx);
		MUTEX_PROF_RESET(arena->pa_shard.edata_cache.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.ecache_dirty.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.ecache_muzzy.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.ecache_retained.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.ecache_pinned.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.decay_dirty.mtx);
		MUTEX_PROF_RESET(arena->pa_shard.pac.decay_muzzy.mtx);
		MUTEX_PROF_RESET(arena->cache_bin_array_descriptor_ql_mtx);
		MUTEX_PROF_RESET(arena->base->mtx);
		sec_mutex_stats_reset(tsdn, &arena->pa_shard.pac.sec);
		if (arena->pa_shard.hpa != NULL) {
			MUTEX_PROF_RESET(arena->pa_shard.hpa->mtx);
			MUTEX_PROF_RESET(arena->pa_shard.hpa->grow_mtx);
			sec_mutex_stats_reset(tsdn, &arena->pa_shard.hpa->sec);
		}

		for (szind_t j = 0; j < SC_NBINS; j++) {
			for (unsigned k = 0; k < bin_infos[j].n_shards; k++) {
				bin_t *bin = arena_get_bin(arena, j, k);
				MUTEX_PROF_RESET(bin->lock);
			}
		}
	}
#undef MUTEX_PROF_RESET
	return 0;
}

CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nmalloc,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nmalloc, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_ndalloc,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.ndalloc, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nrequests,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nrequests, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_curregs,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.curregs, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nfills,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nfills, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nflushes,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nflushes, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nslabs,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nslabs, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nreslabs,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.reslabs, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_curslabs,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.curslabs, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_bins_j_nonfull_slabs,
    arenas_i(mib[2])->astats->bstats[mib[4]].stats_data.nonfull_slabs, size_t)

static const ctl_named_node_t *
stats_arenas_i_bins_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	if (j >= SC_NBINS) {
		return NULL;
	}
	return super_stats_arenas_i_bins_j_node;
}

CTL_RO_CGEN(config_stats, stats_arenas_i_lextents_j_nmalloc,
    locked_read_u64_unsynchronized(
        &arenas_i(mib[2])->astats->lstats[mib[4]].nmalloc),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_lextents_j_ndalloc,
    locked_read_u64_unsynchronized(
        &arenas_i(mib[2])->astats->lstats[mib[4]].ndalloc),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_lextents_j_nrequests,
    locked_read_u64_unsynchronized(
        &arenas_i(mib[2])->astats->lstats[mib[4]].nrequests),
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_lextents_j_curlextents,
    arenas_i(mib[2])->astats->lstats[mib[4]].curlextents, size_t)

static const ctl_named_node_t *
stats_arenas_i_lextents_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	if (j >= SC_NSIZES - SC_NBINS) {
		return NULL;
	}
	return super_stats_arenas_i_lextents_j_node;
}

CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_ndirty,
    arenas_i(mib[2])->astats->estats[mib[4]].ndirty, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_nmuzzy,
    arenas_i(mib[2])->astats->estats[mib[4]].nmuzzy, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_nretained,
    arenas_i(mib[2])->astats->estats[mib[4]].nretained, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_npinned,
    arenas_i(mib[2])->astats->estats[mib[4]].npinned, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_dirty_bytes,
    arenas_i(mib[2])->astats->estats[mib[4]].dirty_bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_muzzy_bytes,
    arenas_i(mib[2])->astats->estats[mib[4]].muzzy_bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_retained_bytes,
    arenas_i(mib[2])->astats->estats[mib[4]].retained_bytes, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_extents_j_pinned_bytes,
    arenas_i(mib[2])->astats->estats[mib[4]].pinned_bytes, size_t)

static const ctl_named_node_t *
stats_arenas_i_extents_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	if (j >= SC_NPSIZES) {
		return NULL;
	}
	return super_stats_arenas_i_extents_j_node;
}

CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_npageslabs,
    arenas_i(mib[2])->astats->hpastats.psset_stats.merged.npageslabs, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_nactive,
    arenas_i(mib[2])->astats->hpastats.psset_stats.merged.nactive, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_ndirty,
    arenas_i(mib[2])->astats->hpastats.psset_stats.merged.ndirty, size_t)

/* Nonhuge slabs */
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_npageslabs_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[0].npageslabs, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_nactive_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[0].nactive, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_ndirty_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[0].ndirty, size_t)

/* Huge slabs */
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_npageslabs_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[1].npageslabs, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_nactive_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[1].nactive, size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_slabs_ndirty_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.slabs[1].ndirty, size_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_npurge_passes,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.npurge_passes,
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_npurges,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.npurges, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_nhugifies,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.nhugifies, uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_nhugify_failures,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.nhugify_failures,
    uint64_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_ndehugifies,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.ndehugifies, uint64_t)

CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_min_extents,
    arenas_i(mib[2])
        ->astats->hpastats.nonderived_stats.hpa_alloc_min_extents[mib[5]],
    uint64_t);
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_max_extents,
    arenas_i(mib[2])
        ->astats->hpastats.nonderived_stats.hpa_alloc_max_extents[mib[5]],
    uint64_t);
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_extents,
    arenas_i(mib[2])
        ->astats->hpastats.nonderived_stats.hpa_alloc_extents[mib[5]],
    uint64_t);
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_ps,
    arenas_i(mib[2])->astats->hpastats.nonderived_stats.hpa_alloc_ps[mib[5]],
    uint64_t);
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_pages_per_ps,
    arenas_i(mib[2])
        ->astats->hpastats.nonderived_stats.hpa_alloc_pages_per_ps[mib[5]],
    uint64_t);
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_alloc_j_extents_per_ps,
    arenas_i(mib[2])
        ->astats->hpastats.nonderived_stats.hpa_alloc_extents_per_ps[mib[5]],
    uint64_t);

/* Full, nonhuge */
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_full_slabs_npageslabs_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[0].npageslabs,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_full_slabs_nactive_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[0].nactive,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_full_slabs_ndirty_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[0].ndirty,
    size_t)

/* Full, huge */
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_full_slabs_npageslabs_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[1].npageslabs,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_full_slabs_nactive_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[1].nactive,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_full_slabs_ndirty_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.full_slabs[1].ndirty,
    size_t)

/* Empty, nonhuge */
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_empty_slabs_npageslabs_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[0].npageslabs,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_empty_slabs_nactive_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[0].nactive,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_empty_slabs_ndirty_nonhuge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[0].ndirty,
    size_t)

/* Empty, huge */
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_empty_slabs_npageslabs_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[1].npageslabs,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_empty_slabs_nactive_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[1].nactive,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_empty_slabs_ndirty_huge,
    arenas_i(mib[2])->astats->hpastats.psset_stats.empty_slabs[1].ndirty,
    size_t)

/* Nonfull, nonhuge */
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_nonhuge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][0]
        .npageslabs,
    size_t)
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_nonhuge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][0]
        .nactive,
    size_t)
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_nonhuge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][0]
        .ndirty,
    size_t)

/* Nonfull, huge */
CTL_RO_CGEN(config_stats,
    stats_arenas_i_hpa_shard_nonfull_slabs_j_npageslabs_huge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][1]
        .npageslabs,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_nonfull_slabs_j_nactive_huge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][1]
        .nactive,
    size_t)
CTL_RO_CGEN(config_stats, stats_arenas_i_hpa_shard_nonfull_slabs_j_ndirty_huge,
    arenas_i(mib[2])
        ->astats->hpastats.psset_stats.nonfull_slabs[mib[5]][1]
        .ndirty,
    size_t)

static const ctl_named_node_t *
stats_arenas_i_hpa_shard_nonfull_slabs_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	if (j >= PSSET_NPSIZES) {
		return NULL;
	}
	return super_stats_arenas_i_hpa_shard_nonfull_slabs_j_node;
}

static const ctl_named_node_t *
stats_arenas_i_hpa_shard_alloc_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	if (j > SEC_MAX_NALLOCS) {
		return NULL;
	}
	return super_stats_arenas_i_hpa_shard_alloc_j_node;
}

#define CTL_HPA_SLABS_GEN(n, slabs)                                            \
	CTL_RO_CGEN(config_stats, n##_npageslabs_nonhuge,                      \
	    (slabs)[0].npageslabs, size_t)                                     \
	CTL_RO_CGEN(                                                           \
	    config_stats, n##_npageslabs_huge, (slabs)[1].npageslabs, size_t)  \
	CTL_RO_CGEN(                                                           \
	    config_stats, n##_nactive_nonhuge, (slabs)[0].nactive, size_t)     \
	CTL_RO_CGEN(                                                           \
	    config_stats, n##_nactive_huge, (slabs)[1].nactive, size_t)        \
	CTL_RO_CGEN(                                                           \
	    config_stats, n##_ndirty_nonhuge, (slabs)[0].ndirty, size_t)       \
	CTL_RO_CGEN(config_stats, n##_ndirty_huge, (slabs)[1].ndirty, size_t)

/*
 * The HPA leaves under n, which read the hpa_shard_stats_t s, and the index
 * callbacks of their alloc and nonfull_slabs buckets, whose index is at bucket
 * in the mib.
 */
#define CTL_HPA_GEN(n, s, bucket)                                              \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_bytes,                   \
	    (s).secstats.bytes, size_t)                                        \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_hits,                    \
	    (s).secstats.total.nhits, size_t)                                  \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_misses,                  \
	    (s).secstats.total.nmisses, size_t)                                \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_dalloc_flush,            \
	    (s).secstats.total.ndalloc_flush, size_t)                          \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_dalloc_noflush,          \
	    (s).secstats.total.ndalloc_noflush, size_t)                        \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_sec_overfills,               \
	    (s).secstats.total.noverfills, size_t)                             \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_npageslabs,            \
	    (s).psset_stats.merged.npageslabs, size_t)                         \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_nactive,               \
	    (s).psset_stats.merged.nactive, size_t)                            \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_ndirty,                \
	    (s).psset_stats.merged.ndirty, size_t)                             \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_npurge_passes,         \
	    (s).nonderived_stats.npurge_passes, uint64_t)                      \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_npurges,               \
	    (s).nonderived_stats.npurges, uint64_t)                            \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_nhugifies,             \
	    (s).nonderived_stats.nhugifies, uint64_t)                          \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_nhugify_failures,      \
	    (s).nonderived_stats.nhugify_failures, uint64_t)                   \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_ndehugifies,           \
	    (s).nonderived_stats.ndehugifies, uint64_t)                        \
	CTL_HPA_SLABS_GEN(stats_##n##_hpa_shard_slabs, (s).psset_stats.slabs)  \
	CTL_HPA_SLABS_GEN(                                                     \
	    stats_##n##_hpa_shard_full_slabs, (s).psset_stats.full_slabs)      \
	CTL_HPA_SLABS_GEN(                                                     \
	    stats_##n##_hpa_shard_empty_slabs, (s).psset_stats.empty_slabs)    \
	CTL_HPA_SLABS_GEN(stats_##n##_hpa_shard_nonfull_slabs_j,               \
	    (s).psset_stats.nonfull_slabs[bucket])                             \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_alloc_j_min_extents,   \
	    (s).nonderived_stats.hpa_alloc_min_extents[bucket], uint64_t)      \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_alloc_j_max_extents,   \
	    (s).nonderived_stats.hpa_alloc_max_extents[bucket], uint64_t)      \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_alloc_j_extents,       \
	    (s).nonderived_stats.hpa_alloc_extents[bucket], uint64_t)          \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_alloc_j_ps,            \
	    (s).nonderived_stats.hpa_alloc_ps[bucket], uint64_t)               \
	CTL_RO_CGEN(config_stats, stats_##n##_hpa_shard_alloc_j_pages_per_ps,  \
	    (s).nonderived_stats.hpa_alloc_pages_per_ps[bucket], uint64_t)     \
	CTL_RO_CGEN(config_stats,                                              \
	    stats_##n##_hpa_shard_alloc_j_extents_per_ps,                      \
	    (s).nonderived_stats.hpa_alloc_extents_per_ps[bucket], uint64_t)   \
	static const ctl_named_node_t *                                        \
	stats_##n##_hpa_shard_nonfull_slabs_j_index(                           \
	    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {        \
		if (i >= PSSET_NPSIZES) {                                      \
			return NULL;                                           \
		}                                                              \
		return super_stats_##n##_hpa_shard_nonfull_slabs_j_node;       \
	}                                                                      \
	static const ctl_named_node_t *stats_##n##_hpa_shard_alloc_j_index(    \
	    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {        \
		if (i > SEC_MAX_NALLOCS) {                                     \
			return NULL;                                           \
		}                                                              \
		return super_stats_##n##_hpa_shard_alloc_j_node;               \
	}

CTL_RO_CGEN(
    config_stats, stats_nhpa_shard_sets, ctl_stats->nhpa_shard_sets, unsigned)

CTL_RO_CGEN(config_stats, stats_hpa_shard_sets_i_size_max,
    ctl_hpa_shard_set(mib[2])->size_max, size_t)
CTL_RO_CGEN(config_stats, stats_hpa_shard_sets_i_nshards,
    ctl_hpa_shard_set(mib[2])->nshards, unsigned)
CTL_HPA_GEN(hpa_shard_sets_i, ctl_hpa_shard_set(mib[2])->stats.hpastats, mib[5])

CTL_RO_CGEN(config_stats, stats_hpa_shard_sets_i_shards_j_initialized,
    ctl_hpa_shard(mib[2], mib[4])->initialized, bool)
CTL_HPA_GEN(hpa_shard_sets_i_shards_j,
    ctl_hpa_shard(mib[2], mib[4])->stats.hpastats, mib[7])
#undef CTL_HPA_GEN
#undef CTL_HPA_SLABS_GEN

static const ctl_named_node_t *
stats_hpa_shard_sets_i_shards_j_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t j) {
	/* mib[2] is the set, which stats_hpa_shard_sets_i_index() checked. */
	assert(miblen == 4);
	malloc_mutex_lock(tsdn, &ctl_mtx);
	bool in_set = j < ctl_hpa_shard_set(mib[2])->nshards;
	malloc_mutex_unlock(tsdn, &ctl_mtx);
	return in_set ? super_stats_hpa_shard_sets_i_shards_j_node : NULL;
}

static const ctl_named_node_t *
stats_hpa_shard_sets_i_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	if (!config_stats) {
		return NULL;
	}
	malloc_mutex_lock(tsdn, &ctl_mtx);
	bool recorded = i < ctl_stats->nhpa_shard_sets;
	malloc_mutex_unlock(tsdn, &ctl_mtx);
	return recorded ? super_stats_hpa_shard_sets_i_node : NULL;
}

static bool
ctl_arenas_i_verify(size_t i, unsigned narenas) {
	size_t a = arenas_i2a_impl(i, narenas, true, true);
	if (a == UINT_MAX || !ctl_arenas->arenas[a]->initialized) {
		return true;
	}

	return false;
}

static const ctl_named_node_t *
stats_arenas_i_index(tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	const ctl_named_node_t *ret;

	malloc_mutex_lock(tsdn, &ctl_mtx);
	if (ctl_arenas_i_verify(i, ctl_narenas_get(tsdn))) {
		ret = NULL;
		goto label_return;
	}

	ret = super_stats_arenas_i_node;
label_return:
	malloc_mutex_unlock(tsdn, &ctl_mtx);
	return ret;
}

/*
 * Given an input array of pointers, output three memory utilization entries of
 * type size_t for each input pointer about the extent it resides in:
 *
 * (a) number of free regions in the extent,
 * (b) number of regions in the extent, and
 * (c) size of the extent in terms of bytes.
 *
 * This API is mainly intended for small class allocations, where extents are
 * used as slab.  In case of large class allocations, the outputs are trivial:
 * "(a)" will be 0, "(b)" will be 1, and "(c)" will be the usable size.
 *
 * Note that multiple input pointers may reside on a same extent so the output
 * fields may contain duplicates.
 *
 * The format of the input/output looks like:
 *
 * input[0]:  1st_pointer_to_query	|  output[0]: 1st_extent_n_free_regions
 *					|  output[1]: 1st_extent_n_regions
 *					|  output[2]: 1st_extent_size
 * input[1]:  2nd_pointer_to_query	|  output[3]: 2nd_extent_n_free_regions
 *					|  output[4]: 2nd_extent_n_regions
 *					|  output[5]: 2nd_extent_size
 * ...					|  ...
 *
 * The input array and size are respectively passed in by newp and newlen, and
 * the output array and size are respectively oldp and *oldlenp.
 *
 * It can be beneficial to define the following macros to make it easier to
 * access the output:
 *
 * #define NFREE_READ(out, i) out[(i) * 3]
 * #define NREGS_READ(out, i) out[(i) * 3 + 1]
 * #define SIZE_READ(out, i) out[(i) * 3 + 2]
 *
 * and then write e.g. NFREE_READ(oldp, i) to fetch the output.  See the unit
 * test test_batch in test/unit/extent_util.c for a concrete example.
 *
 * A typical workflow would be composed of the following steps:
 *
 * (1) flush tcache: mallctl("thread.tcache.flush", ...)
 * (2) initialize input array of pointers to query fragmentation
 * (3) allocate output array to hold utilization statistics
 * (4) query utilization: mallctl("experimental.utilization.batch_query", ...)
 * (5) (optional) decide if it's worthwhile to defragment; otherwise stop here
 * (6) disable tcache: mallctl("thread.tcache.enabled", ...)
 * (7) defragment allocations with significant fragmentation, e.g.:
 *         for each allocation {
 *             if it's fragmented {
 *                 malloc(...);
 *                 memcpy(...);
 *                 free(...);
 *             }
 *         }
 * (8) enable tcache: mallctl("thread.tcache.enabled", ...)
 *
 * The application can determine the significance of fragmentation themselves
 * relying on the statistics returned, both at the overall level i.e. step "(5)"
 * and at individual allocation level i.e. within step "(7)".  Possible choices
 * are:
 *
 * (a) whether memory utilization ratio is below certain threshold,
 * (b) whether memory consumption is above certain threshold, or
 * (c) some combination of the two.
 *
 * The caller needs to make sure that the input/output arrays are valid and
 * their sizes are proper as well as matched, meaning:
 *
 * (a) newlen = n_pointers * sizeof(const void *)
 * (b) *oldlenp = n_pointers * sizeof(size_t) * 3
 * (c) n_pointers > 0
 *
 * Otherwise, the function immediately returns EINVAL without touching anything.
 *
 * In the rare case where there's no associated extent found for some pointers,
 * rather than immediately terminating the computation and raising an error,
 * the function simply zeros out the corresponding output fields and continues
 * the computation until all input pointers are handled.  The motivations of
 * such a design are as follows:
 *
 * (a) The function always either processes nothing or processes everything, and
 * never leaves the output half touched and half untouched.
 *
 * (b) It facilitates usage needs especially common in C++.  A vast variety of
 * C++ objects are instantiated with multiple dynamic memory allocations.  For
 * example, std::string and std::vector typically use at least two allocations,
 * one for the metadata and one for the actual content.  Other types may use
 * even more allocations.  When inquiring about utilization statistics, the
 * caller often wants to examine into all such allocations, especially internal
 * one(s), rather than just the topmost one.  The issue comes when some
 * implementations do certain optimizations to reduce/aggregate some internal
 * allocations, e.g. putting short strings directly into the metadata, and such
 * decisions are not known to the caller.  Therefore, we permit pointers to
 * memory usages that may not be returned by previous malloc calls, and we
 * provide the caller a convenient way to identify such cases.
 */
static int
experimental_utilization_batch_query_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	int ret;

	assert(sizeof(inspect_extent_util_stats_t) == sizeof(size_t) * 3);

	const size_t len = newlen / sizeof(const void *);
	if (oldp == NULL || oldlenp == NULL || newp == NULL || newlen == 0
	    || newlen != len * sizeof(const void *)
	    || *oldlenp != len * sizeof(inspect_extent_util_stats_t)) {
		ret = EINVAL;
		goto label_return;
	}

	void                       **ptrs = (void **)newp;
	inspect_extent_util_stats_t *util_stats =
	    (inspect_extent_util_stats_t *)oldp;
	size_t i;
	for (i = 0; i < len; ++i) {
		inspect_extent_util_stats_get(tsd_tsdn(tsd), ptrs[i],
		    &util_stats[i].nfree, &util_stats[i].nregs,
		    &util_stats[i].size);
	}
	ret = 0;

label_return:
	return ret;
}

static int
experimental_prof_recent_alloc_max_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (!(config_prof && opt_prof)) {
		return ENOENT;
	}

	ssize_t old_max = 0;
	int     ret = 0;
	if (newp != NULL) {
		ssize_t max;
		ret = ctl_write(&max, sizeof(max), newp, newlen);
		if (ret == 0 && max < -1) {
			ret = EINVAL;
		}
		if (ret == 0) {
			old_max = prof_recent_alloc_max_ctl_write(tsd, max);
		}
	} else {
		old_max = prof_recent_alloc_max_ctl_read();
	}
	if (ret == 0) {
		ret = ctl_read(oldp, oldlenp, &old_max, sizeof(old_max));
	}
	return ret;
}

typedef struct write_cb_packet_s write_cb_packet_t;
struct write_cb_packet_s {
	write_cb_t *write_cb;
	void       *cbopaque;
};

static int
experimental_prof_recent_alloc_dump_ctl(tsd_t *tsd, const size_t *mib,
    size_t miblen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	if (!(config_prof && opt_prof)) {
		return ENOENT;
	}

	assert(sizeof(write_cb_packet_t) == sizeof(void *) * 2);

	int ret = ctl_writeonly(oldp, oldlenp);
	if (ret != 0) {
		return ret;
	}

	write_cb_packet_t write_cb_packet;
	ret = ctl_assured_write(
	    &write_cb_packet, sizeof(write_cb_packet), newp, newlen);
	if (ret != 0) {
		return ret;
	}

	prof_recent_alloc_dump(
	    tsd, write_cb_packet.write_cb, write_cb_packet.cbopaque);
	return 0;
}

static int
prof_stats_bins_i_live_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned     binind = 0;
	prof_stats_t stats;

	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return ENOENT;
	}

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&binind, mib, 3);
	}
	if (ret == 0 && binind >= SC_NBINS) {
		ret = EINVAL;
	}
	if (ret == 0) {
		prof_stats_get_live(tsd, (szind_t)binind, &stats);
		ret = ctl_read(oldp, oldlenp, &stats, sizeof(stats));
	}
	return ret;
}

static int
prof_stats_bins_i_accum_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned     binind = 0;
	prof_stats_t stats;

	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return ENOENT;
	}

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&binind, mib, 3);
	}
	if (ret == 0 && binind >= SC_NBINS) {
		ret = EINVAL;
	}
	if (ret == 0) {
		prof_stats_get_accum(tsd, (szind_t)binind, &stats);
		ret = ctl_read(oldp, oldlenp, &stats, sizeof(stats));
	}
	return ret;
}

static const ctl_named_node_t *
prof_stats_bins_i_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return NULL;
	}
	if (i >= SC_NBINS) {
		return NULL;
	}
	return super_prof_stats_bins_i_node;
}

static int
prof_stats_lextents_i_live_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned     lextent_ind = 0;
	prof_stats_t stats;

	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return ENOENT;
	}

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&lextent_ind, mib, 3);
	}
	if (ret == 0 && lextent_ind >= SC_NSIZES - SC_NBINS) {
		ret = EINVAL;
	}
	if (ret == 0) {
		prof_stats_get_live(
		    tsd, (szind_t)(lextent_ind + SC_NBINS), &stats);
		ret = ctl_read(oldp, oldlenp, &stats, sizeof(stats));
	}
	return ret;
}

static int
prof_stats_lextents_i_accum_ctl(tsd_t *tsd, const size_t *mib, size_t miblen,
    void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
	unsigned     lextent_ind = 0;
	prof_stats_t stats;

	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return ENOENT;
	}

	int ret = ctl_readonly(newp, newlen);
	if (ret == 0) {
		ret = ctl_mib_unsigned(&lextent_ind, mib, 3);
	}
	if (ret == 0 && lextent_ind >= SC_NSIZES - SC_NBINS) {
		ret = EINVAL;
	}
	if (ret == 0) {
		prof_stats_get_accum(
		    tsd, (szind_t)(lextent_ind + SC_NBINS), &stats);
		ret = ctl_read(oldp, oldlenp, &stats, sizeof(stats));
	}
	return ret;
}

static const ctl_named_node_t *
prof_stats_lextents_i_index(
    tsdn_t *tsdn, const size_t *mib, size_t miblen, size_t i) {
	if (!(config_prof && opt_prof && opt_prof_stats)) {
		return NULL;
	}
	if (i >= SC_NSIZES - SC_NBINS) {
		return NULL;
	}
	return super_prof_stats_lextents_i_node;
}
