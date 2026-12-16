#ifndef TEST_STRESS_PA_STATS_H
#define TEST_STRESS_PA_STATS_H

#include "jemalloc/internal/hpa_shard_set.h"
#include "jemalloc/internal/pa.h"
#include "pa_trace.h"

typedef struct {
	uint64_t nalloc[2], bytes[2]; /* Indexed by extent_pai_t. */
	uint64_t ndalloc, resize_moves;
} counts_t;

/* Include requests above the largest HPA band in the denominator. */
typedef struct {
	uint64_t count, bytes;
	uint64_t source_count, source_bytes;
	uint64_t hpa_count, hpa_bytes;
} coverage_t;

typedef struct {
	coverage_t bands[HPA_SHARD_SET_NBANDS + 1];
	coverage_t total;
} pa_stats_t;

void pa_stats_record(pa_stats_t *stats, const pa_event_t *event, bool hpa);
void pa_stats_summary(const pa_stats_t *stats);
void pa_stats_write_coverage(const pa_stats_t *stats, FILE *out);
void pa_stats_header(FILE *out);
void pa_stats_row(FILE *out, size_t operation_count, uint64_t elapsed_ns,
    unsigned shard_id, int set_id, size_t set_size_max, const counts_t *counts,
    hpa_shard_t *hpa, pac_t *pac);

#endif /* TEST_STRESS_PA_STATS_H */
