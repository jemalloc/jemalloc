#ifndef JEMALLOC_INTERNAL_STATS_H
#define JEMALLOC_INTERNAL_STATS_H

#include "jemalloc/internal/jemalloc_preamble.h"
#include "jemalloc/internal/jemalloc_internal_types.h"
#include "jemalloc/internal/thread_event_registry.h"
#include "jemalloc/internal/tsd_types.h"

/*  OPTION(opt,		var_name,	default,	set_value_to) */
#define STATS_PRINT_OPTIONS                                                    \
	OPTION('J', json, false, true)                                         \
	OPTION('g', general, true, false)                                      \
	OPTION('m', merged, config_stats, false)                               \
	OPTION('d', destroyed, config_stats, false)                            \
	OPTION('a', unmerged, config_stats, false)                             \
	OPTION('b', bins, true, false)                                         \
	OPTION('l', large, true, false)                                        \
	OPTION('x', mutex, true, false)                                        \
	OPTION('e', extents, true, false)                                      \
	OPTION('h', hpa, config_stats, false)

enum {
#define OPTION(o, v, d, s) stats_print_option_num_##v,
	STATS_PRINT_OPTIONS
#undef OPTION
	    stats_print_tot_num_options
};

/* Options for stats_print. */
extern bool opt_stats_print;
extern char opt_stats_print_opts[stats_print_tot_num_options + 1];

/* Utilities for stats_interval. */
extern int64_t opt_stats_interval;
extern char    opt_stats_interval_opts[stats_print_tot_num_options + 1];

/*
 * If set, stats_print and stats_interval output goes to files named
 * "<prefix>.<pid>.<seq>.stats" instead of through malloc_message().
 */
#define STATS_PREFIX_LEN (PATH_MAX + 1)
extern char opt_stats_prefix[STATS_PREFIX_LEN];

typedef int(stats_open_file_t)(const char *, int);
extern stats_open_file_t *JET_MUTABLE stats_open_file;
typedef ssize_t(stats_write_file_t)(int, const void *, size_t);
extern stats_write_file_t *JET_MUTABLE stats_write_file;

#define STATS_INTERVAL_DEFAULT -1
/*
 * Batch-increment the counter to reduce synchronization overhead.  Each thread
 * merges after (interval >> LG_BATCH_SIZE) bytes of allocations; also limit the
 * BATCH_MAX for accuracy when the interval is huge (which is expected).
 */
#define STATS_INTERVAL_ACCUM_LG_BATCH_SIZE 6
#define STATS_INTERVAL_ACCUM_BATCH_MAX (4 << 20)

/* Per thread batch accum size for stats_interval; read by thread event. */
extern uint64_t stats_interval_accum_batch;

/* Only accessed by thread event. */
extern te_base_cb_t stats_interval_te_handler;

/* Implements je_malloc_stats_print. */
void stats_print(write_cb_t *write_cb, void *cbopaque, const char *opts);
/* Print for opt.stats_print and opt.stats_interval, honoring stats_prefix. */
void stats_dump(const char *opts);

bool stats_boot(void);
void stats_prefork(tsdn_t *tsdn);
void stats_postfork_parent(tsdn_t *tsdn);
void stats_postfork_child(tsdn_t *tsdn);

#endif /* JEMALLOC_INTERNAL_STATS_H */
