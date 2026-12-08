#include "jemalloc/internal/jemalloc_preamble.h"

#include "jemalloc/internal/peak.h"
#include "jemalloc/internal/peak_event.h"
#include "jemalloc/internal/thread_event.h"
#include "jemalloc/internal/thread_event_registry.h"

/* Update the peak with current tsd state. */
void
peak_event_update(tsd_t *tsd) {
	uint64_t alloc = tsd_thread_allocated_get(tsd);
	uint64_t dalloc = tsd_thread_deallocated_get(tsd);
	peak_t  *peak = tsd_peakp_get(tsd);
	peak_update(peak, alloc, dalloc);
}

/* Set current state to zero. */
void
peak_event_zero(tsd_t *tsd) {
	uint64_t alloc = tsd_thread_allocated_get(tsd);
	uint64_t dalloc = tsd_thread_deallocated_get(tsd);
	peak_t  *peak = tsd_peakp_get(tsd);
	peak_set_zero(peak, alloc, dalloc);
#ifdef JEMALLOC_STATS
	/* The pending wait may count headroom below the old peak. */
	te_event_wait_set(tsd, true, te_alloc_peak, PEAK_EVENT_WAIT);
#endif
}

uint64_t
peak_event_max(tsd_t *tsd) {
	peak_t *peak = tsd_peakp_get(tsd);
	return peak_max(peak);
}

/*
 * The net bytes can exceed the recorded peak by PEAK_EVENT_WAIT only after the
 * thread allocates its headroom below the peak plus that much.
 */
static uint64_t
peak_event_new_event_wait(tsd_t *tsd) {
	peak_t *peak = tsd_peakp_get(tsd);
	int64_t net = (int64_t)(tsd_thread_allocated_get(tsd)
	    - tsd_thread_deallocated_get(tsd) - peak->adjustment);
	/* Unsigned, so that the difference cannot overflow. */
	uint64_t headroom = (int64_t)peak->cur_max > net
	    ? peak->cur_max - (uint64_t)net
	    : 0;
	return headroom < TE_MAX_START_WAIT - PEAK_EVENT_WAIT
	    ? PEAK_EVENT_WAIT + headroom
	    : TE_MAX_START_WAIT;
}

static uint64_t
peak_event_postponed_event_wait(tsd_t *tsd) {
	return TE_MIN_START_WAIT;
}

static void
peak_event_handler(tsd_t *tsd) {
	peak_event_update(tsd);
}

static te_enabled_t
peak_event_enabled(void) {
	return config_stats ? te_enabled_yes : te_enabled_no;
}

/* Handles alloc only; see PEAK_EVENT_WAIT. */
te_base_cb_t peak_te_handler = {
    .enabled = &peak_event_enabled,
    .new_event_wait = &peak_event_new_event_wait,
    .postponed_event_wait = &peak_event_postponed_event_wait,
    .event_handler = &peak_event_handler,
};
