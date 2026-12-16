#include "test/jemalloc_test.h"
#include "jemalloc/internal/arenas_management.h"
#include "jemalloc/internal/extent.h"
#include "jemalloc/internal/extent_mmap.h"
#include "jemalloc/internal/hpa_shard_set.h"
#include "jemalloc/internal/pa.h"
#include "jemalloc/internal/prng.h"
#include <getopt.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pa_config.h"
#include "pa_stats.h"
#include "pa_trace.h"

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

typedef struct {
	pa_config_t     cfg;
	pa_trace_t      trace;
	pa_stats_t      stats;
	replay_arena_t *arenas;
	counts_t       *set_counts[HPA_SHARD_SET_NBANDS];
	extent_hooks_t  pac_hooks;
	pa_central_t    central;
	base_t         *central_base;
	nstime_t        now;
} pa_replay_t;

/* The clock and extent hook callbacks have no replay context argument. */
static pa_replay_t *active_replay;

static void
replay_time(nstime_t *time) {
	if (nstime_compare(time, &active_replay->now) < 0) {
		*time = active_replay->now;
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
boot_shard_sets(tsdn_t *tsdn, pa_replay_t *r) {
	hpa_shard_sets_t *sets = &hpa_shard_sets_global;
	if (hpa_shard_sets_boot(tsdn, sets, r->central_base, &r->central.hpa,
	        &arena_emap_global, &r->arenas[0].pa.edata_cache,
	        &r->cfg.layout, &r->cfg.hpa_opts, &r->cfg.hpa_sec)) {
		return true;
	}
	for (unsigned s = 0; s < sets->nsets; s++) {
		const hpa_shard_set_t *set = &sets->sets[s];
		r->set_counts[s] = base_alloc(tsdn, r->central_base,
		    set->nshards * sizeof(counts_t), CACHELINE);
		if (r->set_counts[s] == NULL) {
			return true;
		}
		printf("Shard set %u: usable sizes up to %zu, %u shards\n", s,
		    set->size_max, set->nshards);
	}
	for (unsigned i = 0; i < r->trace.narenas && i < manual_arena_base;
	    i++) {
		pa_shard_enable_hpa_sets(&r->arenas[i].pa);
	}
	return false;
}

/* Keep offsets of aligned PAC splits independent of mmap placement. */
static void *
replay_map(extent_hooks_t *hooks, void *new_addr, size_t size, size_t alignment,
    bool *zero, bool *commit, unsigned ind) {
	if (new_addr == NULL) {
		alignment = max_zu(
		    alignment, active_replay->trace.max_alignment[ind]);
	}
	return ehooks_default_extent_hooks.alloc(
	    hooks, new_addr, size, alignment, zero, commit, ind);
}

static bool
init_arena(tsdn_t *tsdn, pa_replay_t *r, unsigned ind) {
	replay_arena_t *a = &r->arenas[ind];
	if (malloc_mutex_init(&a->stats_mtx, "pa_shard_stats",
	        WITNESS_RANK_OMIT, malloc_mutex_rank_exclusive)) {
		return true;
	}
	const extent_hooks_t *hooks = opt_retain
	        && r->trace.max_alignment[ind] > PAGE
	    ? &r->pac_hooks
	    : &ehooks_default_extent_hooks;
	base_t               *base = base_new(
            tsdn, ind, hooks, /* metadata_use_hooks */ false);
	if (base == NULL) {
		return true;
	}
	/* As in arena_create_huge_arena() without background threads. */
	bool huge = r->cfg.narenas != 0 && ind == r->cfg.narenas
	    && r->cfg.oversize_threshold <= SC_LARGE_MAXCLASS;
	ssize_t dirty = r->cfg.dirty_decay_ms;
	ssize_t muzzy = r->cfg.muzzy_decay_ms;
	if (pa_shard_init(tsdn, &a->pa, &r->central, &arena_emap_global, base,
	        ind, &a->stats, &a->stats_mtx, &r->now,
	        r->cfg.oversize_threshold, huge && dirty > 0 ? 0 : dirty,
	        huge && muzzy > 0 ? 0 : muzzy)) {
		base_delete(tsdn, base);
		return true;
	}
	seed_decay(&a->pa.pac.decay_dirty, 2 * ind);
	seed_decay(&a->pa.pac.decay_muzzy, 2 * ind + 1);
	if (r->cfg.hpa && (!r->cfg.shard_sets || ind >= manual_arena_base)) {
		return pa_shard_enable_hpa(
		    tsdn, &a->pa, &r->cfg.hpa_opts, &r->cfg.hpa_sec);
	}
	return false;
}

static bool
init_replay(tsdn_t *tsdn, pa_replay_t *r) {
	/* The default extent hooks consult the JET arena for DSS precedence. */
	for (unsigned i = 0; i < r->trace.narenas; i++) {
		if (arena_get(tsdn, i, true) == NULL) {
			fprintf(stderr, "Cannot initialize JET arena %u\n", i);
			return true;
		}
	}
	nstime_update = replay_time;
	opt_pac_sec_opts = r->cfg.pac_sec;
	init_system_thp_mode = r->cfg.system_thp_mode;
	opt_experimental_hpa_start_huge_if_thp_always =
	    r->cfg.start_huge_if_thp_always;
	opt_experimental_hpa_enforce_hugify = r->cfg.enforce_hugify;
	if (r->cfg.shard_sets) {
		manual_arena_base_set(r->cfg.narenas == 0 ? r->trace.narenas
		                                          : r->cfg.narenas
		            + (r->cfg.oversize_threshold <= SC_LARGE_MAXCLASS));
	}
	r->pac_hooks = ehooks_default_extent_hooks;
	r->pac_hooks.alloc = replay_map;
	r->pac_hooks.dalloc =
	    NULL; /* Retain mappings, as in ehooks_dalloc_will_fail. */
	r->central_base = base_new(
	    tsdn, 0, &ehooks_default_extent_hooks, false);
	if (r->central_base == NULL) {
		return true;
	}
	r->arenas = base_alloc(tsdn, r->central_base,
	    r->trace.narenas * sizeof(replay_arena_t), CACHELINE);
	hpa_hooks_t hooks = hpa_hooks_default;
	hooks.hugify = replay_hugify;
	hooks.purge = hooks.dehugify = replay_advice;
	hooks.vectorized_purge = replay_purge_batch;
	if (r->arenas == NULL
	    || pa_central_init(
	        &r->central, r->central_base, r->cfg.hpa, &hooks)) {
		return true;
	}
	for (unsigned i = 0; i < r->trace.narenas; i++) {
		if (init_arena(tsdn, r, i)) {
			fprintf(stderr, "Cannot initialize PA arena %u\n", i);
			return true;
		}
	}
	return r->cfg.shard_sets && boot_shard_sets(tsdn, r);
}

static hpa_shard_t *
set_shard(hpa_shard_set_t *set, unsigned j) {
	return (hpa_shard_t *)atomic_load_p(&set->shards[j], ATOMIC_ACQUIRE);
}

static void
destroy_replay(tsdn_t *tsdn, pa_replay_t *r) {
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
	for (unsigned i = 0; r->arenas != NULL && i < r->trace.narenas; i++) {
		pa_shard_t *pa = &r->arenas[i].pa;
		if (pa->base != NULL) {
			pa_shard_flush(tsdn, pa, /* all */ true);
			pa_shard_destroy(tsdn, pa);
			base_delete(tsdn, pa->base);
		}
	}
	if (r->central_base != NULL) {
		base_delete(tsdn, r->central_base);
	}
}

static void
print_all_stats(pa_replay_t *r, FILE *out, size_t operation_count) {
	uint64_t elapsed = nstime_ns(&r->now);
	for (unsigned i = 0; i < r->trace.narenas; i++) {
		replay_arena_t *a = &r->arenas[i];
		if (!pa_shard_on_hpa_sets(&a->pa)) {
			pa_stats_row(out, operation_count, elapsed, i, -1, 0,
			    &a->counts, a->pa.ever_used_hpa ? &a->pa.hpa : NULL,
			    &a->pa.pac);
		} else if (a->counts.nalloc[EXTENT_PAI_PAC] != 0) {
			pa_stats_row(out, operation_count, elapsed, i, -2, 0,
			    &a->counts, NULL, &a->pa.pac);
		}
	}
	for (unsigned s = 0; s < hpa_shard_sets_global.nsets; s++) {
		hpa_shard_set_t *set = &hpa_shard_sets_global.sets[s];
		for (unsigned j = 0; j < set->nshards; j++) {
			hpa_shard_t *hpa = set_shard(set, j);
			if (hpa != NULL) {
				pa_stats_row(out, operation_count, elapsed, j,
				    (int)s, set->size_max, &r->set_counts[s][j],
				    hpa, NULL);
			}
		}
	}
}

static counts_t *
allocation_counts(
    pa_replay_t *r, replay_arena_t *a, edata_t *edata, size_t usize) {
	if (!pa_shard_on_hpa_sets(&a->pa)
	    || edata_pai_get(edata) != EXTENT_PAI_HPA) {
		return &a->counts;
	}
	hpa_shard_set_t *set = hpa_shard_sets_lookup(
	    &hpa_shard_sets_global, usize);
	hpa_shard_t *owner = hpdata_shard_get(edata_ps_get(edata));
	assert(set != NULL && set_shard(set, owner->ind) == owner);
	return &r->set_counts[set - hpa_shard_sets_global.sets][owner->ind];
}

static bool
allocate(tsdn_t *tsdn, pa_replay_t *r, replay_arena_t *a, allocation_t *record,
    const pa_event_t *event) {
	bool   move = event->operation == PA_RESIZE;
	size_t size = move ? event->resize_size : event->size_or_alloc_index;
	/*
	 * An allocation records the zero flag already passed to pa_alloc.
	 * An expansion records the caller's request. For a replacement, apply
	 * the same threshold as arena_extent_alloc_large.
	 */
	bool zero = event->zero
	    && (!move || event->usize >= r->cfg.calloc_madvise_threshold);
	bool     work = false;
	edata_t *edata = pa_alloc(tsdn, &a->pa, size, event->usize,
	    move ? PAGE : event->alignment, event->slab, zero, event->guarded,
	    &work);
	if (work) {
		pa_shard_handle_deferred_work(tsdn, &a->pa);
	}
	if (edata == NULL) {
		return true;
	}
	extent_pai_t pai = edata_pai_get(edata);
	counts_t    *counts = allocation_counts(r, a, edata, event->usize);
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
resize_extent(tsdn_t *tsdn, pa_replay_t *r, replay_arena_t *a,
    allocation_t *record, const pa_event_t *event, size_t *moves) {
	pa_shard_t *pa = &a->pa;
	edata_t    *edata = record->edata;
	size_t      old_size = edata_size_get(edata);
	size_t      new_size = event->resize_size;
	if (old_size == new_size || (new_size < old_size && event->zero)
	    || edata_guarded_get(edata) || edata_slab_get(edata)) {
		return true;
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
	if (allocate(tsdn, r, a, record, event)) {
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
    pa_replay_t *r, allocation_t *records, FILE *stats, size_t interval) {
	pa_trace_t *trace = &r->trace;
	size_t      nallocs = 0, frees = 0, moves = 0;
	tsd_t      *tsd = tsd_fetch();
	tsdn_t     *tsdn = tsd_tsdn(tsd);
	for (size_t i = 0; i < trace->count; i++) {
		pa_event_t e;
		if (pa_trace_next(trace, &e) != 1
		    || (e.operation == PA_ALLOC && nallocs == trace->nallocs)) {
			fprintf(stderr, "Trace changed at line %zu\n", i + 2);
			return true;
		}
		nstime_init(&r->now, e.nsecs);
		tsd_sec_shard_set(tsd,
		    sec_slot(e.tid, EXTENT_PAI_HPA, r->cfg.hpa_sec.nshards));
		tsd_pac_sec_shard_set(tsd,
		    sec_slot(e.tid, EXTENT_PAI_PAC, r->cfg.pac_sec.nshards));
		replay_arena_t *a = &r->arenas[e.arena % r->trace.narenas];
		pa_shard_t     *shard = &a->pa;
		if (e.operation == PA_ALLOC) {
			allocation_t *record = &records[nallocs++];
			if (allocate(tsdn, r, a, record, &e)) {
				fprintf(stderr,
				    "PA allocation failed at event %zu\n", i);
				return true;
			}
			bool hpa = edata_pai_get(record->edata)
			    == EXTENT_PAI_HPA;
			pa_stats_record(&r->stats, &e, hpa);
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
				if (e.slab != edata_slab_get(edata)
				    || e.guarded != edata_guarded_get(edata)
				    || e.usize != edata_usize_get(edata)) {
					fprintf(stderr,
					    "Free metadata mismatch at event %zu\n",
					    i);
					return true;
				}
				deallocate(tsdn, shard, record);
				frees++;
			} else if (resize_extent(
			               tsdn, r, a, record, &e, &moves)) {
				fprintf(stderr,
				    "PA resize failed at event %zu\n", i);
				return true;
			}
		}
		if (r->cfg.dirty_decay_ms > 0 || r->cfg.muzzy_decay_ms > 0) {
			pa_shard_do_deferred_work(tsdn, shard, false);
		}
		if (stats != NULL
		    && ((interval != 0 && (i + 1) % interval == 0)
		        || i + 1 == trace->count)) {
			print_all_stats(r, stats, i + 1);
		}
	}
	printf(
	    "Total allocations: %zu\nTotal deallocations: %zu\n"
	    "Active allocations: %zu\n",
	    nallocs, frees, nallocs - frees);
	printf("Resize moves: %zu\n", moves);
	pa_stats_summary(&r->stats);
	return false;
}

static bool
run_replay(pa_replay_t *r, FILE *stats, size_t interval) {
	const pa_trace_t *trace = &r->trace;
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

	active_replay = r;
	bool failed = init_replay(tsdn, r);
	if (!failed) {
		failed = simulate_trace(r, records, stats, interval);
		for (size_t i = 0; i < trace->nallocs; i++) {
			edata_t *edata = records[i].edata;
			if (edata != NULL) {
				bool     work = false;
				unsigned ind = edata_arena_ind_get(edata);
				pa_dalloc(
				    tsdn, &r->arenas[ind].pa, edata, &work);
			}
		}
	}
	destroy_replay(tsdn, r);
	manual_arena_base_set(saved_manual_base);
	opt_pac_sec_opts = saved_pac_sec;
	init_system_thp_mode = saved_thp_mode;
	opt_experimental_hpa_start_huge_if_thp_always = saved_start_huge;
	opt_experimental_hpa_enforce_hugify = saved_enforce_hugify;
	nstime_update = saved_clock;
	active_replay = NULL;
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
	    "  -h, --help                Show this help\n");
}

static bool
parse_count(const char *value, size_t *out) {
	char *end;
	errno = 0;
	uintmax_t n = strtoumax(value, &end, 10);
	if (*value < '0' || *value > '9' || *end != '\0' || errno != 0
	    || n > SIZE_MAX) {
		fprintf(stderr, "Invalid count: %s\n", value);
		return true;
	}
	*out = (size_t)n;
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

static bool
stat_parent(const char *path, const char *name, struct stat *st) {
	if (name == path) {
		return stat(".", st) != 0;
	}
	size_t len = name - path;
	char  *dir = malloc(len + 1);
	if (dir == NULL) {
		return true;
	}
	memcpy(dir, path, len);
	dir[len] = '\0';
	bool failed = stat(dir, st) != 0;
	free(dir);
	return failed;
}

typedef struct {
	const char *path;
	const char *name;
	struct stat parent;
	char       *temp;
	FILE       *file;
	mode_t      mode;
} output_t;

/* The two output names can alias even when neither file exists yet. */
static bool
same_output(const output_t *a, const output_t *b) {
	return a->path != NULL && b->path != NULL
	    && (same_file(a->path, b->path)
	        || (a->parent.st_dev == b->parent.st_dev
	            && a->parent.st_ino == b->parent.st_ino
	            && strcmp(a->name, b->name) == 0));
}

static bool
output_check(output_t *out) {
	if (out->path == NULL) {
		return false;
	}
	if (*out->path == '\0') {
		fprintf(stderr, "Empty output filename\n");
		return true;
	}
	const char *slash = strrchr(out->path, '/');
	out->name = slash == NULL ? out->path : slash + 1;
	if (stat_parent(out->path, out->name, &out->parent)) {
		perror(out->path);
		return true;
	}
	struct stat st;
	if (lstat(out->path, &st) == 0) {
		if (!S_ISREG(st.st_mode)) {
			fprintf(
			    stderr, "%s is not a regular file\n", out->path);
			return true;
		}
		if (access(out->path, W_OK) != 0) {
			perror(out->path);
			return true;
		}
		/* A sticky directory can forbid replacing a writable file. */
		uid_t uid = geteuid();
		if ((out->parent.st_mode & S_ISVTX) && uid != 0
		    && uid != st.st_uid && uid != out->parent.st_uid) {
			fprintf(stderr,
			    "Cannot replace %s in sticky directory\n",
			    out->path);
			return true;
		}
		out->mode = st.st_mode & 0777;
	} else if (errno == ENOENT) {
		mode_t mask = umask(0);
		umask(mask);
		out->mode = 0666 & ~mask;
	} else {
		perror(out->path);
		return true;
	}
	return false;
}

/* Keep each temporary in the destination directory for atomic rename. */
static bool
output_open(output_t *out) {
	if (out->path == NULL) {
		return false;
	}
	const char suffix[] = ".XXXXXX";
	size_t     len = strlen(out->path);
	char      *name = malloc(len + sizeof(suffix));
	if (name == NULL) {
		perror(out->path);
		return true;
	}
	memcpy(name, out->path, len);
	memcpy(name + len, suffix, sizeof(suffix));
	int fd = mkstemp(name);
	if (fd == -1) {
		perror(out->path);
		free(name);
		return true;
	}
	out->temp = name;
	out->file = fdopen(fd, "w");
	if (out->file == NULL) {
		perror(out->path);
		close(fd);
		return true;
	}
	return false;
}

static bool
output_close(output_t *out) {
	if (out->file == NULL) {
		return false;
	}
	bool failed = ferror(out->file) != 0;
	failed |= fchmod(fileno(out->file), out->mode) != 0;
	failed |= fclose(out->file) != 0;
	if (failed) {
		fprintf(stderr, "Cannot finish writing %s\n", out->path);
	}
	return failed;
}

static bool
output_finish(output_t *out, bool failed) {
	if (out->temp != NULL) {
		if (!failed && rename(out->temp, out->path) != 0) {
			perror(out->path);
			failed = true;
		}
		if (failed) {
			unlink(out->temp);
		}
		free(out->temp);
	}
	return failed;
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
	    {"help", no_argument, NULL, 'h'}, {NULL, 0, NULL, 0}};
	return getopt_long(argc, argv, "o:i:n:h", options, NULL);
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
	if (mallctl("epoch", NULL, NULL, NULL, 0) != 0 || opt_hpa
	    || background_thread_enabled() || timer_scale_get() != 1
	    || opt_retain != retain
	    || opt_lg_extent_max_active_fit
	        != LG_EXTENT_MAX_ACTIVE_FIT_DEFAULT) {
		fprintf(stderr,
		    "Replay needs "
#ifdef JEMALLOC_PREFIX
		    JEMALLOC_CPREFIX
#endif
		    "MALLOC_CONF='hpa:false,background_thread:false,"
		    "timer_scale:1,retain:%s,lg_extent_max_active_fit:%d'\n",
		    retain ? "true" : "false",
		    LG_EXTENT_MAX_ACTIVE_FIT_DEFAULT);
		return 1;
	}
	pa_replay_t replay = {
	    .cfg = pa_config_default(), .now = NSTIME_ZERO_INITIALIZER};
	pa_config_t *cfg = &replay.cfg;
	if (config != NULL && pa_config_load(cfg, config)) {
		return 1;
	}
	optind = 1;
	while ((opt = next_option(argc, argv)) != -1) {
		switch (opt) {
		case 'O':
			if (pa_config_parse(cfg, optarg)) {
				return 1;
			}
			break;
		case 'S':
			if (pa_config_set(
			        cfg, "hpa_shard_sets_nshards", optarg)) {
				return 1;
			}
			cfg->hpa = cfg->shard_sets = true;
			break;
		case 'L':
			if (pa_config_set(cfg, "hpa_slab_max_alloc", optarg)) {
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
	if (pa_config_validate(cfg)) {
		return 1;
	}
	output_t stats = {.path = output};
	output_t coverage = {.path = coverage_file};
	if (output_check(&stats) || output_check(&coverage)) {
		return 1;
	}
	if (same_file(output, path) || same_file(coverage_file, path)
	    || same_file(output, config) || same_file(coverage_file, config)
	    || same_output(&stats, &coverage)) {
		fprintf(stderr,
		    "Inputs, statistics and coverage need separate files\n");
		return 1;
	}
	pa_trace_t *trace = &replay.trace;
	if (pa_trace_open(trace, path, (unsigned)remap)) {
		return 1;
	}
	if (remap != 0) {
		cfg->narenas = 0;
	}
	bool failed = true;
	printf("Replaying %zu events across %u arenas\n", trace->count,
	    trace->narenas);
	pa_config_print(cfg, trace->narenas);
	if (output_open(&stats) || output_open(&coverage)) {
		goto done;
	}
	if (stats.file != NULL) {
		pa_stats_header(stats.file);
	}
	failed = run_replay(&replay, stats.file, interval);
	if (!failed && coverage.file != NULL) {
		pa_stats_write_coverage(&replay.stats, coverage.file);
	}
done:
	pa_trace_close(trace);
	/* Validate both streams first. Each rename commits one file. */
	failed |= output_close(&stats);
	failed |= output_close(&coverage);
	failed = output_finish(&stats, failed);
	bool stats_published = !failed && stats.path != NULL;
	failed = output_finish(&coverage, failed);
	if (failed && stats_published) {
		fprintf(stderr, "Updated %s but could not publish %s\n",
		    stats.path, coverage.path);
	}
	return failed ? 1 : 0;
}
