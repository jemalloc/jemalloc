#include "test/jemalloc_test.h"
#include <inttypes.h>

#include "pa_stats.h"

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

void
pa_stats_record(pa_stats_t *stats, const pa_event_t *event, bool hpa) {
	unsigned band = 0;
	while (band < HPA_SHARD_SET_NBANDS
	    && event->usize > hpa_shard_set_band_max[band]) {
		band++;
	}
	coverage_add(&stats->bands[band], event, hpa);
	coverage_add(&stats->total, event, hpa);
}

void
pa_stats_summary(const pa_stats_t *stats) {
	const coverage_t *total = &stats->total;
	printf("HPA coverage: %" PRIu64 "/%" PRIu64 " requests, %" PRIu64
	       "/%" PRIu64 " extent bytes\n",
	    total->hpa_count, total->count, total->hpa_bytes, total->bytes);
	printf("Source HPA: %" PRIu64 " requests, %" PRIu64 " extent bytes\n",
	    total->source_count, total->source_bytes);
}

static void
coverage_row(FILE *out, const coverage_t *stats) {
	fprintf(out,
	    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
	    ",%" PRIu64 "\n",
	    stats->count, stats->bytes, stats->source_count,
	    stats->source_bytes, stats->hpa_count, stats->hpa_bytes);
}

void
pa_stats_write_coverage(const pa_stats_t *stats, FILE *out) {
	fprintf(out,
	    "usize_max,alloc_count,alloc_bytes,source_hpa_count,"
	    "source_hpa_bytes,hpa_count,hpa_bytes\n");
	for (unsigned i = 0; i <= HPA_SHARD_SET_NBANDS; i++) {
		if (stats->bands[i].count == 0) {
			continue;
		}
		if (i == HPA_SHARD_SET_NBANDS) {
			fputs("above_hugepage", out);
		} else {
			fprintf(out, "%zu", hpa_shard_set_band_max[i]);
		}
		coverage_row(out, &stats->bands[i]);
	}
	fputs("all", out);
	coverage_row(out, &stats->total);
}

void
pa_stats_header(FILE *out) {
	fputs(
	    "operation_count,shard_id,alloc_count,dealloc_count,active_bytes,"
	    "total_pageslabs,full_pageslabs_total,empty_pageslabs_total,hugified_pageslabs,"
	    "full_pageslabs_non_huge,full_pageslabs_huge,"
	    "empty_pageslabs_non_huge,empty_pageslabs_huge,"
	    "dirty_bytes,nhugifies,nhugify_failures,ndehugifies,"
	    "npurge_passes,npurges,set_id,set_size_max,hpa_active_bytes,"
	    "pac_active_bytes,hpa_alloc_count,pac_alloc_count,hpa_sec_bytes,"
	    "pac_dirty_bytes,pac_muzzy_bytes,pac_sec_bytes,elapsed_ns,resize_moves,"
	    "hpa_sec_hits,hpa_sec_misses,hpa_sec_dalloc_flush,hpa_sec_overfills,"
	    "pac_sec_hits,pac_sec_misses,pac_sec_dalloc_flush,pac_sec_overfills\n",
	    out);
}

static void
print_sec_stats(FILE *out, const sec_bin_stats_t *total) {
	fprintf(out, ",%zu,%zu,%zu,%zu", total->nhits, total->nmisses,
	    total->ndalloc_flush, total->noverfills);
}

void
pa_stats_row(FILE *out, size_t operation_count, uint64_t elapsed_ns,
    unsigned shard_id, int set_id, size_t set_size_max, const counts_t *counts,
    hpa_shard_t *hpa, pac_t *pac) {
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
	    ",%zu,%zu,%zu,%zu,%" PRIu64 ",%" PRIu64,
	    ps->merged.ndirty * PAGE, stats.nonderived_stats.nhugifies,
	    stats.nonderived_stats.nhugify_failures,
	    stats.nonderived_stats.ndehugifies,
	    stats.nonderived_stats.npurge_passes,
	    stats.nonderived_stats.npurges, set_id, set_size_max, hpa_bytes,
	    pac_bytes, hpa_allocs, pac_allocs, stats.secstats.bytes, pac_dirty,
	    pac_muzzy, pac_sec.bytes, elapsed_ns, counts->resize_moves);
	print_sec_stats(out, &stats.secstats.total);
	print_sec_stats(out, &pac_sec.total);
	fputc('\n', out);
}
