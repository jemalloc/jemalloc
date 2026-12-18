#include "test/jemalloc_test.h"
#include "jemalloc/internal/arenas_management.h"
#include "jemalloc/internal/extent.h"
#include "jemalloc/internal/extent_mmap.h"
#include "jemalloc/internal/hpa_shard_set.h"
#include "jemalloc/internal/pa.h"
#include "jemalloc/internal/prng.h"
#include "jemalloc/internal/san.h"
#define JEMALLOC_JET
#include "jemalloc/internal/conf.h"
#undef JEMALLOC_JET
#include <getopt.h>
#include <inttypes.h>
#include <sys/stat.h>

#include "pa_config.h"

typedef enum { PA_ALLOC = 0, PA_DALLOC = 1, PA_RESIZE = 2 } pa_op_t;

typedef struct {
	unsigned arena;
	pa_op_t  operation;
	size_t   size_or_alloc_index;
	uint64_t nsecs;
	bool     slab;
	size_t   usize, resize_size, alignment;
	bool     zero, guarded;
	unsigned source_pai;
	uint32_t tid;
} pa_event_t;

typedef struct {
	FILE    *file;
	unsigned columns;
	size_t   count, nallocs;
	uint64_t start;
} trace_t;

typedef struct {
	uint64_t nalloc[2], bytes[2]; /* Indexed by extent_pai_t. */
	uint64_t ndalloc, resize_moves;
} counts_t;

typedef struct {
	edata_t  *edata;
	counts_t *counts;
	unsigned  source_arena, source_pai;
} allocation_t;

typedef struct {
	pa_shard_t       pa;
	pa_shard_stats_t stats;
	malloc_mutex_t   stats_mtx;
	counts_t         counts;
} replay_arena_t;

/* The TSD rtree cache requires a single emap, including JET's own lookups. */
extern emap_t jet_arena_emap_global;

static pa_config_t     cfg;
static replay_arena_t *replay_arenas;
static unsigned        narenas;
static size_t          max_alignment[MALLOCX_ARENA_LIMIT];
static extent_hooks_t  pac_hooks;
static counts_t       *set_counts[HPA_SHARD_SET_NBANDS];
static pa_central_t    central;
static base_t         *central_base;
static nstime_t        now = NSTIME_ZERO_INITIALIZER;

static void
replay_time(nstime_t *time) {
	if (nstime_compare(time, &now) < 0) {
		*time = now;
	}
}

/* Replay the HPA state transitions without advising the host kernel. */
static void
replay_advice(void *ptr, size_t size) {
	(void)ptr;
	(void)size;
}

static bool
replay_purge_batch(void *vec, size_t vlen, size_t nbytes) {
	(void)vec;
	(void)vlen;
	(void)nbytes;
	return false;
}

static bool
replay_hugify(void *ptr, size_t size, bool sync) {
	(void)ptr;
	(void)size;
	(void)sync;
	return false;
}

/* decay_init seeds both the first deadline and future jitter from an address. */
static void
seed_decay(decay_t *decay, uint64_t seed) {
	if (decay_ms_read(decay) > 0) {
		decay->jitter_state = seed;
		decay->deadline = decay->epoch;
		nstime_add(&decay->deadline, &decay->interval);
		nstime_iadd(&decay->deadline,
		    prng_range_u64(
		        &decay->jitter_state, nstime_ns(&decay->interval)));
	}
}

static bool
boot_shard_sets(tsdn_t *tsdn) {
	hpa_shard_sets_t *sets = &hpa_shard_sets_global;
	if (hpa_shard_sets_boot(tsdn, sets, central_base, &central.hpa,
	        &jet_arena_emap_global, &replay_arenas[0].pa.edata_cache,
	        &cfg.layout, &cfg.hpa_opts, &cfg.hpa_sec)) {
		return true;
	}
	for (unsigned s = 0; s < sets->nsets; s++) {
		const hpa_shard_set_t *set = &sets->sets[s];
		set_counts[s] = base_alloc(tsdn, central_base,
		    set->nshards * sizeof(counts_t), CACHELINE);
		if (set_counts[s] == NULL) {
			return true;
		}
		printf("Shard set %u: usable sizes up to %zu, %u shards\n", s,
		    set->size_max, set->nshards);
	}
	for (unsigned i = 0; i < narenas && i < manual_arena_base; i++) {
		pa_shard_enable_hpa_sets(&replay_arenas[i].pa);
	}
	return false;
}

/* Keep offsets of aligned PAC splits independent of mmap placement. */
static void *
replay_map(extent_hooks_t *hooks, void *new_addr, size_t size, size_t alignment,
    bool *zero, bool *commit, unsigned ind) {
	if (new_addr == NULL) {
		alignment = max_zu(alignment, max_alignment[ind]);
	}
	return ehooks_default_extent_hooks.alloc(
	    hooks, new_addr, size, alignment, zero, commit, ind);
}

static bool
init_arena(tsdn_t *tsdn, unsigned ind) {
	replay_arena_t *a = &replay_arenas[ind];
	if (malloc_mutex_init(&a->stats_mtx, "pa_shard_stats",
	        WITNESS_RANK_OMIT, malloc_mutex_rank_exclusive)) {
		return true;
	}
	const extent_hooks_t *hooks = opt_retain && max_alignment[ind] > PAGE
	    ? &pac_hooks
	    : &ehooks_default_extent_hooks;
	base_t               *base = base_new(
            tsdn, ind, hooks, /* metadata_use_hooks */ false);
	if (base == NULL) {
		return true;
	}
	/* As in arena_create_huge_arena() without background threads. */
	bool huge = cfg.narenas != 0 && ind == cfg.narenas
	    && cfg.oversize_threshold <= SC_LARGE_MAXCLASS;
	ssize_t dirty = cfg.dirty_decay_ms;
	ssize_t muzzy = cfg.muzzy_decay_ms;
	if (pa_shard_init(tsdn, &a->pa, &central, &jet_arena_emap_global, base,
	        ind, &a->stats, &a->stats_mtx, &now, cfg.oversize_threshold,
	        huge && dirty > 0 ? 0 : dirty, huge && muzzy > 0 ? 0 : muzzy)) {
		base_delete(tsdn, base);
		return true;
	}
	seed_decay(&a->pa.pac.decay_dirty, 2 * ind);
	seed_decay(&a->pa.pac.decay_muzzy, 2 * ind + 1);
	if (cfg.hpa && (!cfg.shard_sets || ind >= manual_arena_base)) {
		return pa_shard_enable_hpa(
		    tsdn, &a->pa, &cfg.hpa_opts, &cfg.hpa_sec);
	}
	return false;
}

static bool
init_replay(tsdn_t *tsdn) {
	/* The default extent hooks consult the JET arena for DSS precedence. */
	for (unsigned i = 0; i < narenas; i++) {
		if (arena_get(tsdn, i, true) == NULL) {
			fprintf(stderr, "Cannot initialize JET arena %u\n", i);
			return true;
		}
	}
	nstime_update = replay_time;
	opt_pac_sec_opts = cfg.pac_sec;
	init_system_thp_mode = cfg.system_thp_mode;
	opt_experimental_hpa_start_huge_if_thp_always =
	    cfg.start_huge_if_thp_always;
	opt_experimental_hpa_enforce_hugify = cfg.enforce_hugify;
	if (cfg.shard_sets) {
		manual_arena_base_set(cfg.narenas == 0 ? narenas
		                                       : cfg.narenas
		            + (cfg.oversize_threshold <= SC_LARGE_MAXCLASS));
	}
	pac_hooks = ehooks_default_extent_hooks;
	pac_hooks.alloc = replay_map;
	pac_hooks.dalloc =
	    NULL; /* Retain mappings, as in ehooks_dalloc_will_fail. */
	central_base = base_new(tsdn, 0, &ehooks_default_extent_hooks, false);
	if (central_base == NULL) {
		return true;
	}
	replay_arenas = base_alloc(
	    tsdn, central_base, narenas * sizeof(replay_arena_t), CACHELINE);
	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.hugify = replay_hugify;
	hooks.purge = hooks.dehugify = replay_advice;
	hooks.vectorized_purge = replay_purge_batch;
	if (replay_arenas == NULL
	    || pa_central_init(&central, central_base, cfg.hpa, &hooks)) {
		return true;
	}
	for (unsigned i = 0; i < narenas; i++) {
		if (init_arena(tsdn, i)) {
			fprintf(stderr, "Cannot initialize PA arena %u\n", i);
			return true;
		}
	}
	return cfg.shard_sets && boot_shard_sets(tsdn);
}

static hpa_shard_t *
set_shard(hpa_shard_set_t *set, unsigned j) {
	return (hpa_shard_t *)atomic_load_p(&set->shards[j], ATOMIC_ACQUIRE);
}

static void
destroy_replay(tsdn_t *tsdn) {
	/* The sets borrow arena 0's edata cache. */
	hpa_shard_sets_t *sets = &hpa_shard_sets_global;
	for (unsigned s = 0; s < sets->nsets; s++) {
		hpa_shard_set_t *set = &sets->sets[s];
		for (unsigned j = 0; j < set->nshards; j++) {
			hpa_shard_t *hpa = set_shard(set, j);
			if (hpa != NULL) {
				hpa_shard_destroy(tsdn, hpa);
			}
		}
	}
	memset(sets, 0, sizeof(*sets));
	for (unsigned i = 0; replay_arenas != NULL && i < narenas; i++) {
		pa_shard_t *pa = &replay_arenas[i].pa;
		if (pa->base != NULL) {
			pa_shard_flush(tsdn, pa, /* all */ true);
			pa_shard_destroy(tsdn, pa);
			base_delete(tsdn, pa->base);
		}
	}
	if (central_base != NULL) {
		base_delete(tsdn, central_base);
	}
}

static bool
parse_unsigned(const char **text, uint64_t *value) {
	const char *p = *text;
	if (*p < '0' || *p > '9') {
		return true;
	}
	uint64_t n = 0;
	do {
		unsigned digit = (unsigned)(*p++ - '0');
		if (n > (UINT64_MAX - digit) / 10) {
			return true;
		}
		n = 10 * n + digit;
	} while (*p >= '0' && *p <= '9');
	*text = p;
	*value = n;
	return false;
}

static bool
parse_event(const char *line, unsigned columns, pa_event_t *event) {
	uint64_t v[12] = {0};
	for (unsigned i = 0; i < columns; i++) {
		if (parse_unsigned(&line, &v[i])
		    || (i + 1 < columns && *line++ != ',')) {
			return true;
		}
	}
	bool full_pa = columns >= 11;
	if (line[strspn(line, "\r\n")] != '\0' || v[0] >= MALLOCX_ARENA_LIMIT
	    || v[1] > PA_RESIZE || v[2] > SIZE_MAX || v[4] > 1
	    || v[5] > SC_LARGE_MAXCLASS || v[6] > SIZE_MAX
	    || v[7] > SC_LARGE_MAXCLASS || v[8] > 1 || v[9] > 1 || v[10] > 1
	    || v[11] > UINT32_MAX) {
		return true;
	}
	*event = (pa_event_t){.arena = (unsigned)v[0],
	    .operation = (pa_op_t)v[1],
	    .size_or_alloc_index = v[2],
	    .nsecs = v[3],
	    .slab = v[4],
	    .usize = columns >= 6 ? v[5] : PAGE,
	    .resize_size = v[6],
	    .alignment = full_pa ? v[7] : PAGE,
	    .zero = v[8],
	    .guarded = v[9],
	    .source_pai = (unsigned)v[10],
	    .tid = (uint32_t)v[11]};
	if (event->operation != PA_ALLOC && v[7] != 0) {
		return true;
	}
	if (event->operation == PA_DALLOC) {
		return event->resize_size != 0 || event->zero;
	}
	size_t size = event->operation == PA_ALLOC ? event->size_or_alloc_index
	                                           : event->resize_size;
	if (event->usize == 0 || event->usize > size || (size & PAGE_MASK) != 0
	    || size > SC_LARGE_MAXCLASS + PAGE) {
		return true;
	}
	if (columns >= 6
	    && (sz_s2u(event->usize) != event->usize
	        || (!event->slab && size != event->usize + sz_large_pad)
	        || (event->slab && event->usize > SC_SMALL_MAXCLASS))) {
		return true;
	}
	if (event->operation == PA_RESIZE) {
		return event->slab || event->guarded;
	}
	size_t a = event->alignment;
	if (event->guarded
	    && (a > PAGE || (!event->slab && size < SC_LARGE_MINCLASS)
	        || san_two_side_guarded_sz(size) > SC_LARGE_MAXCLASS)) {
		return true;
	}
	return event->resize_size != 0 || a == 0 || (a & (a - 1)) != 0;
}

static unsigned
trace_columns(char *line) {
	static const char header[] =
	    "shard_ind,operation,size_or_alloc_index,nsecs,is_frequent,"
	    "usize,resize_size,alignment,zero,guarded,pai,tid";
	size_t len = strcspn(line, "\r\n");
	if (len > strlen(header) || memcmp(line, header, len) != 0
	    || (header[len] != ',' && header[len] != '\0')) {
		return 0;
	}
	unsigned columns = 1;
	for (size_t i = 0; i < len; i++) {
		columns += line[i] == ',';
	}
	return (columns >= 4 && columns <= 7) || columns >= 11 ? columns : 0;
}

/* Size the index once. Service traces can have hundreds of millions of events. */
static bool
scan_trace(trace_t *trace, unsigned remap) {
	char line[512];
	if (fgets(line, sizeof(line), trace->file) == NULL
	    || (trace->columns = trace_columns(line)) == 0) {
		fprintf(stderr, "Invalid replay header\n");
		return true;
	}
	if (cfg.shard_sets && trace->columns < 6) {
		fprintf(stderr,
		    "Shard sets require a usable-size trace (pa or hpa-usize)\n");
		return true;
	}
	fpos_t pos;
	if (fgetpos(trace->file, &pos) != 0) {
		perror("Trace position");
		return true;
	}
	uint64_t previous = 0;
	while (fgets(line, sizeof(line), trace->file) != NULL) {
		pa_event_t event;
		/* Leave room for the next PAC decay deadline. */
		if (parse_event(line, trace->columns, &event)
		    || event.nsecs < previous
		    || (trace->count != 0
		        && event.nsecs - trace->start > INT64_MAX)) {
			fprintf(stderr,
			    "Invalid or unsorted trace at line %zu\n",
			    trace->count + 2);
			return true;
		}
		if (trace->count == 0) {
			trace->start = event.nsecs;
		}
		previous = event.nsecs;
		if (event.arena >= narenas) {
			narenas = event.arena + 1;
		}
		unsigned ind = remap == 0 ? event.arena : event.arena % remap;
		max_alignment[ind] = max_zu(
		    max_alignment[ind], event.alignment);
		trace->nallocs += event.operation == PA_ALLOC;
		trace->count++;
	}
	if (ferror(trace->file) || fsetpos(trace->file, &pos) != 0) {
		perror("Trace read");
		return true;
	}
	if (trace->nallocs == 0) {
		fprintf(stderr, "No allocations to replay\n");
		return true;
	}
	return false;
}

/* Include requests above the largest HPA band in the denominator. */
typedef struct {
	uint64_t count, bytes;
	uint64_t source_count, source_bytes;
	uint64_t hpa_count, hpa_bytes;
} coverage_t;
static coverage_t coverage[HPA_SHARD_SET_NBANDS + 1];
static coverage_t total;

static void
coverage_add(coverage_t *stats, const pa_event_t *event, bool hpa) {
	size_t bytes = event->size_or_alloc_index;
	stats->count++;
	stats->bytes += bytes;
	if (event->source_pai == EXTENT_PAI_HPA) {
		stats->source_count++;
		stats->source_bytes += bytes;
	}
	if (hpa) {
		stats->hpa_count++;
		stats->hpa_bytes += bytes;
	}
}

static void
coverage_row(FILE *out, const coverage_t *stats, bool has_pai) {
	fprintf(out, ",%" PRIu64 ",%" PRIu64 ",", stats->count, stats->bytes);
	if (has_pai) {
		fprintf(out, "%" PRIu64 ",%" PRIu64, stats->source_count,
		    stats->source_bytes);
	} else {
		fputc(',', out);
	}
	fprintf(out, ",%" PRIu64 ",%" PRIu64 "\n", stats->hpa_count,
	    stats->hpa_bytes);
}

static bool
write_coverage(const char *filename, const trace_t *trace) {
	FILE *out = fopen(filename, "w");
	if (out == NULL) {
		perror(filename);
		return true;
	}
	fprintf(out,
	    "usize_max,alloc_count,alloc_bytes,source_hpa_count,"
	    "source_hpa_bytes,hpa_count,hpa_bytes\n");
	for (unsigned i = 0; i <= HPA_SHARD_SET_NBANDS; i++) {
		if (coverage[i].count == 0) {
			continue;
		}
		if (trace->columns < 6) {
			fputs("unknown", out);
		} else if (i == HPA_SHARD_SET_NBANDS) {
			fputs("above_hugepage", out);
		} else {
			fprintf(out, "%zu", hpa_shard_set_band_max[i]);
		}
		coverage_row(out, &coverage[i], trace->columns >= 11);
	}
	fputs("all", out);
	coverage_row(out, &total, trace->columns >= 11);
	bool error = ferror(out);
	return fclose(out) != 0 || error;
}

static const char stats_header[] =
    "operation_count,shard_id,alloc_count,dealloc_count,active_bytes,"
    "total_pageslabs,full_pageslabs_total,empty_pageslabs_total,hugified_pageslabs,"
    "full_pageslabs_non_huge,full_pageslabs_huge,"
    "empty_pageslabs_non_huge,empty_pageslabs_huge,"
    "dirty_bytes,nhugifies,nhugify_failures,ndehugifies,"
    "npurge_passes,npurges,set_id,set_size_max,hpa_active_bytes,"
    "pac_active_bytes,hpa_alloc_count,pac_alloc_count,hpa_sec_bytes,"
    "pac_dirty_bytes,pac_muzzy_bytes,pac_sec_bytes,elapsed_ns,resize_moves\n";

static void
print_stats(FILE *out, size_t operation_count, unsigned shard_id, int set_id,
    size_t set_size_max, const counts_t *counts, hpa_shard_t *hpa, pac_t *pac) {
	hpa_shard_stats_t stats = {0};
	sec_stats_t       pac_sec = {0};
	size_t            pac_dirty = 0, pac_muzzy = 0;
	if (hpa != NULL) {
		hpa_shard_stats_merge(tsd_tsdn(tsd_fetch()), hpa, &stats);
	}
	if (pac != NULL) {
		sec_stats_merge(tsd_tsdn(tsd_fetch()), &pac->sec, &pac_sec);
		pac_dirty = ecache_npages_get(&pac->ecache_dirty) * PAGE;
		pac_muzzy = ecache_npages_get(&pac->ecache_muzzy) * PAGE;
	}
	psset_stats_t *ps = &stats.psset_stats;
	uint64_t       hpa_bytes = counts->bytes[EXTENT_PAI_HPA];
	uint64_t       pac_bytes = counts->bytes[EXTENT_PAI_PAC];
	uint64_t       hpa_allocs = counts->nalloc[EXTENT_PAI_HPA];
	uint64_t       pac_allocs = counts->nalloc[EXTENT_PAI_PAC];
	assert(ps->merged.nactive * PAGE == hpa_bytes + stats.secstats.bytes);

	fprintf(out, "%zu,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,",
	    operation_count, shard_id, hpa_allocs + pac_allocs, counts->ndalloc,
	    hpa_bytes + pac_bytes, ps->merged.npageslabs);
	if (config_stats) {
		size_t full = ps->full_slabs[0].npageslabs
		    + ps->full_slabs[1].npageslabs;
		size_t empty = ps->empty_slabs[0].npageslabs
		    + ps->empty_slabs[1].npageslabs;
		fprintf(out, "%zu,%zu,%zu,%zu,%zu,%zu,%zu,", full, empty,
		    ps->slabs[1].npageslabs, ps->full_slabs[0].npageslabs,
		    ps->full_slabs[1].npageslabs, ps->empty_slabs[0].npageslabs,
		    ps->empty_slabs[1].npageslabs);
	} else {
		fputs(",,,,,,,", out);
	}
	fprintf(out,
	    "%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
	    ",%d,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
	    ",%zu,%zu,%zu,%zu,%" PRIu64 ",%" PRIu64 "\n",
	    ps->merged.ndirty * PAGE, stats.nonderived_stats.nhugifies,
	    stats.nonderived_stats.nhugify_failures,
	    stats.nonderived_stats.ndehugifies,
	    stats.nonderived_stats.npurge_passes,
	    stats.nonderived_stats.npurges, set_id, set_size_max, hpa_bytes,
	    pac_bytes, hpa_allocs, pac_allocs, stats.secstats.bytes, pac_dirty,
	    pac_muzzy, pac_sec.bytes, nstime_ns(&now), counts->resize_moves);
}

static void
print_all_stats(FILE *out, size_t operation_count) {
	for (unsigned i = 0; i < narenas; i++) {
		replay_arena_t *a = &replay_arenas[i];
		if (!pa_shard_on_hpa_sets(&a->pa)) {
			print_stats(out, operation_count, i, -1, 0, &a->counts,
			    a->pa.ever_used_hpa ? &a->pa.hpa : NULL,
			    &a->pa.pac);
		} else if (a->counts.nalloc[EXTENT_PAI_PAC] != 0) {
			print_stats(out, operation_count, i, -2, 0, &a->counts,
			    NULL, &a->pa.pac);
		}
	}
	for (unsigned s = 0; s < hpa_shard_sets_global.nsets; s++) {
		hpa_shard_set_t *set = &hpa_shard_sets_global.sets[s];
		for (unsigned j = 0; j < set->nshards; j++) {
			hpa_shard_t *hpa = set_shard(set, j);
			if (hpa != NULL) {
				print_stats(out, operation_count, j, (int)s,
				    set->size_max, &set_counts[s][j], hpa,
				    NULL);
			}
		}
	}
}

static counts_t *
allocation_counts(replay_arena_t *a, edata_t *edata, size_t usize) {
	if (!pa_shard_on_hpa_sets(&a->pa)
	    || edata_pai_get(edata) != EXTENT_PAI_HPA) {
		return &a->counts;
	}
	hpa_shard_set_t *set = hpa_shard_sets_lookup(
	    &hpa_shard_sets_global, usize);
	hpa_shard_t *owner = hpdata_shard_get(edata_ps_get(edata));
	assert(set != NULL && set_shard(set, owner->ind) == owner);
	return &set_counts[set - hpa_shard_sets_global.sets][owner->ind];
}

static bool
allocate(tsdn_t *tsdn, replay_arena_t *a, allocation_t *record,
    const pa_event_t *event) {
	bool     move = event->operation == PA_RESIZE;
	size_t   size = move ? event->resize_size : event->size_or_alloc_index;
	bool     work = false;
	edata_t *edata = pa_alloc(tsdn, &a->pa, size, event->usize,
	    move ? PAGE : event->alignment, event->slab, event->zero,
	    event->guarded, &work);
	if (work) {
		pa_shard_handle_deferred_work(tsdn, &a->pa);
	}
	if (edata == NULL) {
		return true;
	}
	extent_pai_t pai = edata_pai_get(edata);
	counts_t    *counts = allocation_counts(a, edata, event->usize);
	*record = (allocation_t){
	    edata, counts, event->arena, event->source_pai};
	counts->nalloc[pai]++;
	counts->bytes[pai] += size;
	counts->resize_moves += move;
	return false;
}

static void
deallocate(tsdn_t *tsdn, pa_shard_t *pa, allocation_t *record) {
	edata_t *edata = record->edata;
	record->counts->bytes[edata_pai_get(edata)] -= edata_size_get(edata);
	record->counts->ndalloc++;
	bool work = false;
	pa_dalloc(tsdn, pa, edata, &work);
	if (work) {
		pa_shard_handle_deferred_work(tsdn, pa);
	}
	record->edata = NULL;
}

static bool
resize_extent(tsdn_t *tsdn, replay_arena_t *a, allocation_t *record,
    const pa_event_t *event, bool full_pa, size_t *moves) {
	pa_shard_t *pa = &a->pa;
	edata_t    *edata = record->edata;
	size_t      old_size = edata_size_get(edata);
	size_t      new_size = event->resize_size;
	if (old_size == new_size || (new_size < old_size && event->zero)
	    || edata_guarded_get(edata)) {
		return true;
	}
	if (edata_slab_get(edata)) {
		/* Physical HPA traces can omit SEC reuse as a large extent. */
		if (full_pa) {
			return true;
		}
		if (old_size > 2 * PAGE) {
			emap_deregister_interior(tsdn, pa->emap, edata);
		}
		edata_slab_set(edata, false);
	}
	szind_t szind = sz_size2index(event->usize);
	bool    work = false;
	bool    failed = new_size > old_size
	       ? pa_expand(tsdn, pa, edata, old_size, new_size, szind, event->zero,
	             &work)
	       : pa_shrink(tsdn, pa, edata, old_size, new_size, szind, &work);
	if (work) {
		pa_shard_handle_deferred_work(tsdn, pa);
	}
	if (!failed) {
		uint64_t *bytes = &record->counts->bytes[edata_pai_get(edata)];
		*bytes = *bytes - old_size + new_size;
		return false;
	}
	/* A different layout can block the original in-place expansion. */
	allocation_t old = *record;
	if (allocate(tsdn, a, record, event)) {
		return true;
	}
	deallocate(tsdn, pa, &old);
	(*moves)++;
	return false;
}

/* Use the same SEC preference for every event on a captured thread. */
static uint8_t
sec_slot(uint32_t tid, extent_pai_t pai, size_t nshards) {
	uint64_t seed = 2 * (uint64_t)tid + pai;
	return nshards <= 1 ? 0 : (uint8_t)prng_range_u64(&seed, nshards);
}

static bool
simulate_trace(
    const trace_t *trace, allocation_t *records, FILE *stats, size_t interval) {
	size_t  nallocs = 0, frees = 0, moves = 0;
	bool    full_pa = trace->columns >= 11;
	tsd_t  *tsd = tsd_fetch();
	tsdn_t *tsdn = tsd_tsdn(tsd);
	char    line[512];
	for (size_t i = 0; i < trace->count; i++) {
		pa_event_t e;
		if (fgets(line, sizeof(line), trace->file) == NULL
		    || parse_event(line, trace->columns, &e)
		    || e.nsecs < trace->start
		    || e.nsecs - trace->start > INT64_MAX
		    || e.nsecs - trace->start < nstime_ns(&now)
		    || (e.operation == PA_ALLOC && nallocs == trace->nallocs)) {
			fprintf(stderr, "Trace changed at line %zu\n", i + 2);
			return true;
		}
		nstime_init(&now, e.nsecs - trace->start);
		tsd_sec_shard_set(
		    tsd, sec_slot(e.tid, EXTENT_PAI_HPA, cfg.hpa_sec.nshards));
		tsd_pac_sec_shard_set(
		    tsd, sec_slot(e.tid, EXTENT_PAI_PAC, cfg.pac_sec.nshards));
		replay_arena_t *a = &replay_arenas[e.arena % narenas];
		pa_shard_t     *shard = &a->pa;
		if (e.operation == PA_ALLOC) {
			allocation_t *record = &records[nallocs++];
			if (allocate(tsdn, a, record, &e)) {
				fprintf(stderr,
				    "PA allocation failed at event %zu\n", i);
				return true;
			}
			bool hpa = edata_pai_get(record->edata)
			    == EXTENT_PAI_HPA;
			unsigned band = 0;
			while (band < HPA_SHARD_SET_NBANDS
			    && e.usize > hpa_shard_set_band_max[band]) {
				band++;
			}
			coverage_add(&coverage[band], &e, hpa);
			coverage_add(&total, &e, hpa);
		} else {
			size_t index = e.size_or_alloc_index;
			if (index >= nallocs || records[index].edata == NULL
			    || records[index].source_arena != e.arena
			    || records[index].source_pai != e.source_pai) {
				fprintf(stderr,
				    "Invalid allocation reference at event %zu\n",
				    i);
				return true;
			}
			allocation_t *record = &records[index];
			if (e.operation == PA_DALLOC) {
				edata_t *edata = record->edata;
				if (full_pa
				    && (e.slab != edata_slab_get(edata)
				        || e.guarded != edata_guarded_get(edata)
				        || e.usize != edata_usize_get(edata))) {
					fprintf(stderr,
					    "Free metadata mismatch at event %zu\n",
					    i);
					return true;
				}
				deallocate(tsdn, shard, record);
				frees++;
			} else if (resize_extent(
			               tsdn, a, record, &e, full_pa, &moves)) {
				fprintf(stderr,
				    "PA resize failed at event %zu\n", i);
				return true;
			}
		}
		if (cfg.dirty_decay_ms > 0 || cfg.muzzy_decay_ms > 0) {
			pa_shard_do_deferred_work(tsdn, shard, false);
		}
		if (stats != NULL
		    && ((interval != 0 && (i + 1) % interval == 0)
		        || i + 1 == trace->count)) {
			print_all_stats(stats, i + 1);
		}
	}
	printf(
	    "Total allocations: %zu\nTotal deallocations: %zu\n"
	    "Active allocations: %zu\n",
	    nallocs, frees, nallocs - frees);
	printf("Resize moves: %zu\n", moves);
	printf("HPA coverage: %" PRIu64 "/%" PRIu64 " requests, %" PRIu64
	       "/%" PRIu64 " extent bytes\n",
	    total.hpa_count, total.count, total.hpa_bytes, total.bytes);
	if (full_pa) {
		printf("Source HPA: %" PRIu64 " requests, %" PRIu64
		       " extent bytes\n",
		    total.source_count, total.source_bytes);
	}
	return false;
}

static bool
run_replay(const trace_t *trace, FILE *stats, size_t interval) {
	allocation_t *records = calloc(trace->nallocs, sizeof(allocation_t));
	if (records == NULL) {
		perror("Allocation index");
		return true;
	}
	tsd_t            *tsd = tsd_fetch();
	tsdn_t           *tsdn = tsd_tsdn(tsd);
	unsigned          saved_manual_base = manual_arena_base;
	system_thp_mode_t saved_thp_mode = init_system_thp_mode;
	bool saved_start_huge = opt_experimental_hpa_start_huge_if_thp_always;
	bool saved_enforce_hugify = opt_experimental_hpa_enforce_hugify;
	sec_opts_t       saved_pac_sec = opt_pac_sec_opts;
	nstime_update_t *saved_clock = nstime_update;
	uint8_t          saved_sec_slot = tsd_sec_shard_get(tsd);
	uint8_t          saved_pac_slot = tsd_pac_sec_shard_get(tsd);

	bool failed = init_replay(tsdn);
	if (!failed) {
		failed = simulate_trace(trace, records, stats, interval);
		for (size_t i = 0; i < trace->nallocs; i++) {
			edata_t *edata = records[i].edata;
			if (edata != NULL) {
				bool     work = false;
				unsigned ind = edata_arena_ind_get(edata);
				pa_dalloc(
				    tsdn, &replay_arenas[ind].pa, edata, &work);
			}
		}
	}
	destroy_replay(tsdn);
	manual_arena_base_set(saved_manual_base);
	opt_pac_sec_opts = saved_pac_sec;
	init_system_thp_mode = saved_thp_mode;
	opt_experimental_hpa_start_huge_if_thp_always = saved_start_huge;
	opt_experimental_hpa_enforce_hugify = saved_enforce_hugify;
	nstime_update = saved_clock;
	tsd_sec_shard_set(tsd, saved_sec_slot);
	tsd_pac_sec_shard_set(tsd, saved_pac_slot);
	free(records);
	return failed;
}

static void
print_usage(const char *program) {
	printf("Usage: %s [options] trace.csv\n", program);
	printf(
	    "  --config FILE             Service key:value settings\n"
	    "  --override KEY:VALUE,...  Override service settings for this replay\n"
	    "  --shard-sets LAYOUT       Enable HPA shard sets, e.g. '4|0|4'\n"
	    "  --hpa-slab-max-alloc N    HPA extent limit in bytes\n"
	    "  --coverage FILE           HPA requests and bytes by usable size\n"
	    "  -o, --output FILE         Write per-shard statistics\n"
	    "  -i, --interval N          Report every N events (0 for final only)\n"
	    "  -n, --nshards N           Map arena indices modulo N\n"
	    "  -s, --sec                 Enable the HPA SEC (default)\n"
	    "  -p, --hpa-only            Disable the HPA SEC\n"
	    "  -h, --help                Show this help\n");
}

static bool
parse_count(const char *value, size_t *out) {
	const char *p = value;
	uint64_t    n;
	if (parse_unsigned(&p, &n) || *p != '\0' || n > SIZE_MAX) {
		fprintf(stderr, "Invalid count: %s\n", value);
		return true;
	}
	*out = n;
	return false;
}

static bool
same_file(const char *a, const char *b) {
	if (a == NULL || b == NULL) {
		return false;
	}
	struct stat x, y;
	return strcmp(a, b) == 0
	    || (stat(a, &x) == 0 && stat(b, &y) == 0 && x.st_dev == y.st_dev
	        && x.st_ino == y.st_ino);
}

static int
next_option(int argc, char **argv) {
	static const struct option options[] = {
	    {"config", required_argument, NULL, 'c'},
	    {"override", required_argument, NULL, 'O'},
	    {"shard-sets", required_argument, NULL, 'S'},
	    {"hpa-slab-max-alloc", required_argument, NULL, 'L'},
	    {"coverage", required_argument, NULL, 'C'},
	    {"output", required_argument, NULL, 'o'},
	    {"interval", required_argument, NULL, 'i'},
	    {"nshards", required_argument, NULL, 'n'},
	    {"sec", no_argument, NULL, 's'},
	    {"hpa-only", no_argument, NULL, 'p'},
	    {"help", no_argument, NULL, 'h'}, {NULL, 0, NULL, 0}};
	return getopt_long(argc, argv, "o:i:n:sph", options, NULL);
}

int
main(int argc, char *argv[]) {
	const char *config = NULL, *output = NULL, *coverage_file = NULL;
	size_t      interval = 100000, remap = 0;
	int         opt;
	/* Load the baseline before any experiment overrides, in either order. */
	while ((opt = next_option(argc, argv)) != -1) {
		if (opt == 'h') {
			print_usage(argv[0]);
			return 0;
		}
		if (opt == '?') {
			return 1;
		}
		if (opt == 'c') {
			if (config != NULL) {
				fprintf(stderr,
				    "Specify only one service configuration\n");
				return 1;
			}
			config = optarg;
		}
	}
	if (optind != argc - 1) {
		print_usage(argv[0]);
		return 1;
	}
	const char *path = argv[optind];
	/* JET owns the global emap, but only the replay may boot shard sets. */
#ifdef JEMALLOC_RETAIN
	const bool retain = true;
#else
	const bool retain = false;
#endif
	if (jet_mallctl("epoch", NULL, NULL, NULL, 0) != 0 || opt_hpa
	    || background_thread_enabled() || timer_scale_get() != 1
	    || opt_retain != retain
	    || opt_lg_extent_max_active_fit
	        != LG_EXTENT_MAX_ACTIVE_FIT_DEFAULT) {
		fprintf(stderr,
		    "Replay needs MALLOC_CONF='hpa:false,background_thread:false,"
		    "timer_scale:1,retain:%s,lg_extent_max_active_fit:%d'\n",
		    retain ? "true" : "false",
		    LG_EXTENT_MAX_ACTIVE_FIT_DEFAULT);
		return 1;
	}
	cfg = pa_config_default();
	if (config != NULL && pa_config_load(&cfg, config)) {
		return 1;
	}
	optind = 1;
	while ((opt = next_option(argc, argv)) != -1) {
		switch (opt) {
		case 's':
			if (cfg.hpa_sec.nshards == 0) {
				cfg.hpa_sec.nshards = SEC_OPTS_NSHARDS_DEFAULT;
			}
			break;
		case 'p':
			cfg.hpa_sec.nshards = 0;
			break;
		case 'O':
			if (pa_config_parse(&cfg, optarg)) {
				return 1;
			}
			break;
		case 'S':
			if (pa_config_set(
			        &cfg, "hpa_shard_sets_nshards", optarg)) {
				return 1;
			}
			cfg.hpa = cfg.shard_sets = true;
			break;
		case 'L':
			if (pa_config_set(&cfg, "hpa_slab_max_alloc", optarg)) {
				return 1;
			}
			break;
		case 'C':
			coverage_file = optarg;
			break;
		case 'o':
			output = optarg;
			break;
		case 'i':
			if (parse_count(optarg, &interval)) {
				return 1;
			}
			break;
		case 'n':
			if (parse_count(optarg, &remap) || remap == 0
			    || remap > MALLOCX_ARENA_LIMIT) {
				fprintf(stderr, "Invalid arena count: %s\n",
				    optarg);
				return 1;
			}
			break;
		}
	}
	if (pa_config_validate(&cfg)) {
		return 1;
	}
	if (same_file(output, path) || same_file(coverage_file, path)
	    || same_file(output, config) || same_file(coverage_file, config)
	    || same_file(output, coverage_file)) {
		fprintf(stderr,
		    "Inputs, statistics and coverage need separate files\n");
		return 1;
	}
	trace_t trace = {.file = fopen(path, "r")};
	if (trace.file == NULL) {
		perror(path);
		return 1;
	}
	FILE *stats = NULL;
	bool  failed = true;
	if (scan_trace(&trace, (unsigned)remap)) {
		goto done;
	}
	if (remap != 0) {
		narenas = (unsigned)remap;
	}
	printf("Replaying %zu events across %u arenas\n", trace.count, narenas);
	pa_config_print(&cfg, narenas);
	if (output != NULL) {
		stats = fopen(output, "w");
		if (stats == NULL) {
			perror(output);
			goto done;
		}
		if (same_file(output, coverage_file)) {
			fprintf(stderr,
			    "Statistics and coverage need separate files\n");
			goto done;
		}
		fputs(stats_header, stats);
	}
	failed = run_replay(&trace, stats, interval);
done:
	fclose(trace.file);
	if (stats != NULL) {
		failed |= ferror(stats) != 0;
		failed |= fclose(stats) != 0;
	}
	if (!failed && coverage_file != NULL) {
		failed = write_coverage(coverage_file, &trace);
	}
	return failed ? 1 : 0;
}
