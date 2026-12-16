#ifndef TEST_STRESS_PA_TRACE_H
#define TEST_STRESS_PA_TRACE_H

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
	size_t   count, nallocs;
	uint64_t start, previous;
	unsigned narenas;
	size_t   max_alignment[MALLOCX_ARENA_LIMIT];
} pa_trace_t;

bool pa_trace_open(pa_trace_t *trace, const char *path, unsigned remap);
/* Return 1 for an event with elapsed nanoseconds, 0 at EOF, -1 on error. */
int  pa_trace_next(pa_trace_t *trace, pa_event_t *event);
void pa_trace_close(pa_trace_t *trace);

#endif /* TEST_STRESS_PA_TRACE_H */
