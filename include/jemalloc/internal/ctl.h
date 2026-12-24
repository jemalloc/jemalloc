#ifndef JEMALLOC_INTERNAL_CTL_H
#define JEMALLOC_INTERNAL_CTL_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/arena_stats.h"
#include "jemalloc/internal/assert.h"
#include "jemalloc/internal/background_thread.h"
#include "jemalloc/internal/bin_stats.h"
#include "jemalloc/internal/hpa.h"
#include "jemalloc/internal/jemalloc_internal_types.h"
#include "jemalloc/internal/malloc_io.h"
#include "jemalloc/internal/mutex_prof.h"
#include "jemalloc/internal/ql.h"
#include "jemalloc/internal/sc.h"
#include "jemalloc/internal/stats.h"

/*
 * Maximum ctl tree depth, that of
 * stats.hpa_shard_sets.<i>.shards.<j>.hpa_shard.nonfull_slabs.<k>.<leaf>.
 */
#define CTL_MAX_DEPTH 9
#define CTL_MULTI_SETTING_MAX_LEN 1000

typedef struct ctl_node_s {
	bool named;
} ctl_node_t;

typedef struct ctl_named_node_s {
	ctl_node_t  node;
	const char *name;
	/* If (nchildren == 0), this is a terminal node. */
	size_t            nchildren;
	const ctl_node_t *children;
	int (*ctl)(
	    tsd_t *, const size_t *, size_t, void *, size_t *, void *, size_t);
} ctl_named_node_t;

typedef struct ctl_indexed_node_s {
	struct ctl_node_s node;
	/*
	 * Returns the node of the index, the last argument, or NULL if there is
	 * none.  The first miblen components of mib lead to it from the root.
	 */
	const ctl_named_node_t *(*index)(
	    tsdn_t *, const size_t *, size_t, size_t);
} ctl_indexed_node_t;

typedef struct ctl_arena_stats_s {
	arena_stats_t astats;

	/* Aggregate stats for small size classes, based on bin stats. */
	size_t   allocated_small;
	uint64_t nmalloc_small;
	uint64_t ndalloc_small;
	uint64_t nrequests_small;
	uint64_t nfills_small;
	uint64_t nflushes_small;

	bin_stats_data_t    bstats[SC_NBINS_MAX];
	arena_stats_large_t lstats[SC_NSIZES - SC_NBINS_MIN];
	pac_estats_t        estats[SC_NPSIZES_MAX];
	hpa_shard_stats_t   hpastats;
} ctl_arena_stats_t;

/*
 * The statistics of a shard of the global HPA shard sets, or of a set's shards
 * added up.
 */
typedef struct ctl_hpa_stats_s {
	hpa_shard_stats_t hpastats;
	mutex_prof_data_t mutex_prof_data[mutex_prof_num_hpa_shard_mutexes];
} ctl_hpa_stats_t;

/* A shard of a global HPA shard set (stats.hpa_shard_sets.<i>.shards.<j>). */
typedef struct ctl_hpa_shard_s {
	/* Whether the shard had been created by the last refresh. */
	bool            initialized;
	ctl_hpa_stats_t stats;
} ctl_hpa_shard_t;

/* Allocated together when a global shard is created, if stats are enabled. */
typedef struct ctl_hpa_shard_container_s {
	hpa_shard_t shard;
	ctl_hpa_shard_t ctl;
} ctl_hpa_shard_container_t;

/* The size to allocate for a shard of the global HPA shard sets. */
static inline size_t
ctl_hpa_shard_alloc_size(void) {
	return config_stats ? sizeof(ctl_hpa_shard_container_t)
	                    : sizeof(hpa_shard_t);
}

/*
 * The ctl record of a shard of the global HPA shard sets, allocated with
 * ctl_hpa_shard_alloc_size(): in stats builds, the shard is the first member
 * of its container.
 */
static inline ctl_hpa_shard_t *
ctl_hpa_shard_record(hpa_shard_t *shard) {
	assert(config_stats);
	return &((ctl_hpa_shard_container_t *)shard)->ctl;
}

/* ctl stats of a global HPA shard sets (stats.hpa_shard_sets.<i>). */
typedef struct ctl_hpa_shard_set_s {
	/* The largest usable size the set serves, inclusive. */
	size_t   size_max;
	unsigned nshards;
	/* The set's shards added up. */
	ctl_hpa_stats_t stats;
	/* The live set's shard pointers; NULL entries have no ctl record. */
	atomic_p_t *shards;
} ctl_hpa_shard_set_t;

typedef struct ctl_stats_s {
	size_t allocated;
	size_t active;
	size_t metadata;
	size_t metadata_edata;
	size_t metadata_rtree;
	size_t metadata_thp;
	size_t resident;
	size_t mapped;
	size_t retained;
	size_t pinned;

	background_thread_stats_t background_thread;
	mutex_prof_data_t mutex_prof_data[mutex_prof_num_global_mutexes];

	/*
	 * The global HPA shard sets, recorded by ctl_init() in the shape they
	 * were booted with, or 0/NULL if they were not booted.  Arenas' own
	 * HPA shards are reported per arena; the merged arena adds both.
	 */
	unsigned             nhpa_shard_sets;
	ctl_hpa_shard_set_t *hpa_shard_sets;
} ctl_stats_t;

typedef struct ctl_arena_s ctl_arena_t;
struct ctl_arena_s {
	unsigned arena_ind;
	bool     initialized;
	ql_elm(ctl_arena_t) destroyed_link;

	/* Basic stats, supported even if !config_stats. */
	unsigned    nthreads;
	const char *dss;
	ssize_t     dirty_decay_ms;
	ssize_t     muzzy_decay_ms;
	size_t      pactive;
	size_t      pdirty;
	size_t      pmuzzy;

	/* NULL if !config_stats. */
	ctl_arena_stats_t *astats;
};

typedef struct ctl_arenas_s {
	uint64_t epoch;
	unsigned narenas;
	ql_head(ctl_arena_t) destroyed;

	/*
	 * Element 0 corresponds to merged stats for extant arenas (accessed via
	 * MALLCTL_ARENAS_ALL), element 1 corresponds to merged stats for
	 * destroyed arenas (accessed via MALLCTL_ARENAS_DESTROYED), and the
	 * remaining MALLOCX_ARENA_LIMIT elements correspond to arenas.
	 */
	ctl_arena_t *arenas[2 + MALLOCX_ARENA_LIMIT];
} ctl_arenas_t;

int ctl_byname(tsd_t *tsd, const char *name, void *oldp, size_t *oldlenp,
    void *newp, size_t newlen);
int ctl_nametomib(tsd_t *tsd, const char *name, size_t *mibp, size_t *miblenp);
int ctl_bymib(tsd_t *tsd, const size_t *mib, size_t miblen, void *oldp,
    size_t *oldlenp, void *newp, size_t newlen);
int ctl_mibnametomib(
    tsd_t *tsd, size_t *mib, size_t miblen, const char *name, size_t *miblenp);
int  ctl_bymibname(tsd_t *tsd, size_t *mib, size_t miblen, const char *name,
     size_t *miblenp, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
size_t ctl_arena_lextent_allocated(unsigned arena_ind, unsigned lextent_ind);
bool ctl_boot(void);
void ctl_prefork(tsdn_t *tsdn);
void ctl_postfork_parent(tsdn_t *tsdn);
void ctl_postfork_child(tsdn_t *tsdn);
void ctl_mtx_assert_held(tsdn_t *tsdn);

#define xmallctl(name, oldp, oldlenp, newp, newlen)                            \
	do {                                                                   \
		if (je_mallctl(name, oldp, oldlenp, newp, newlen) != 0) {      \
			malloc_printf(                                         \
			    "<jemalloc>: Failure in xmallctl(\"%s\", ...)\n",  \
			    name);                                             \
			abort();                                               \
		}                                                              \
	} while (0)

#define xmallctlnametomib(name, mibp, miblenp)                                 \
	do {                                                                   \
		if (je_mallctlnametomib(name, mibp, miblenp) != 0) {           \
			malloc_printf(                                         \
			    "<jemalloc>: Failure in "                          \
			    "xmallctlnametomib(\"%s\", ...)\n",                \
			    name);                                             \
			abort();                                               \
		}                                                              \
	} while (0)

#define xmallctlbymib(mib, miblen, oldp, oldlenp, newp, newlen)                \
	do {                                                                   \
		if (je_mallctlbymib(mib, miblen, oldp, oldlenp, newp, newlen)  \
		    != 0) {                                                    \
			malloc_write(                                          \
			    "<jemalloc>: Failure in xmallctlbymib()\n");       \
			abort();                                               \
		}                                                              \
	} while (0)

#define xmallctlmibnametomib(mib, miblen, name, miblenp)                       \
	do {                                                                   \
		if (ctl_mibnametomib(tsd_fetch(), mib, miblen, name, miblenp)  \
		    != 0) {                                                    \
			malloc_write(                                          \
			    "<jemalloc>: Failure in ctl_mibnametomib()\n");    \
			abort();                                               \
		}                                                              \
	} while (0)

#define xmallctlbymibname(                                                     \
    mib, miblen, name, miblenp, oldp, oldlenp, newp, newlen)                   \
	do {                                                                   \
		if (ctl_bymibname(tsd_fetch(), mib, miblen, name, miblenp,     \
		        oldp, oldlenp, newp, newlen)                           \
		    != 0) {                                                    \
			malloc_write(                                          \
			    "<jemalloc>: Failure in ctl_bymibname()\n");       \
			abort();                                               \
		}                                                              \
	} while (0)

#endif /* JEMALLOC_INTERNAL_CTL_H */
