#include "test/jemalloc_test.h"
#include "jemalloc/internal/san.h"

#include "pa_trace.h"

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
line_end(const char *p) {
	return *p == '\0' || strcmp(p, "\n") == 0 || strcmp(p, "\r\n") == 0;
}

static bool
parse_event(const char *line, pa_event_t *event) {
	uint64_t v[12];
	for (unsigned i = 0; i < ARRAY_SIZE(v); i++) {
		if ((i != 0 && *line++ != ',')
		    || parse_unsigned(&line, &v[i])) {
			return true;
		}
	}
	if (!line_end(line) || v[0] >= MALLOCX_ARENA_LIMIT || v[1] > PA_RESIZE
	    || v[2] > SIZE_MAX || v[4] > 1 || v[5] == 0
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
	    .usize = v[5],
	    .resize_size = v[6],
	    .alignment = v[7],
	    .zero = v[8],
	    .guarded = v[9],
	    .source_pai = (unsigned)v[10],
	    .tid = (uint32_t)v[11]};
	if (event->operation != PA_ALLOC && event->alignment != 0) {
		return true;
	}
	if (event->operation == PA_DALLOC) {
		return event->resize_size != 0 || event->zero;
	}
	size_t size = event->operation == PA_ALLOC ? event->size_or_alloc_index
	                                           : event->resize_size;
	if (event->usize > size || (size & PAGE_MASK) != 0
	    || size > SC_LARGE_MAXCLASS + PAGE) {
		return true;
	}
	if (sz_s2u(event->usize) != event->usize
	    || (!event->slab && size != event->usize + sz_large_pad)
	    || (event->slab && event->usize > SC_SMALL_MAXCLASS)) {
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

int
pa_trace_next(pa_trace_t *trace, pa_event_t *event) {
	char line[512];
	if (fgets(line, sizeof(line), trace->file) == NULL) {
		return ferror(trace->file) ? -1 : 0;
	}
	if (parse_event(line, event) || event->nsecs < trace->previous) {
		return -1;
	}
	if (trace->count == 0) {
		trace->start = event->nsecs;
	}
	trace->previous = event->nsecs;
	event->nsecs -= trace->start;
	/* Leave room for the next PAC decay deadline. */
	return event->nsecs > INT64_MAX ? -1 : 1;
}

/* Size the index once. Service traces can have hundreds of millions of events. */
static bool
scan_trace(pa_trace_t *trace, unsigned remap) {
	static const char header[] =
	    "shard_ind,operation,size_or_alloc_index,nsecs,is_frequent,"
	    "usize,resize_size,alignment,zero,guarded,pai,tid";
	char line[512];
	if (fgets(line, sizeof(line), trace->file) == NULL
	    || strncmp(line, header, sizeof(header) - 1) != 0
	    || !line_end(line + sizeof(header) - 1)) {
		fprintf(stderr, "Invalid replay header\n");
		return true;
	}
	fpos_t pos;
	if (fgetpos(trace->file, &pos) != 0) {
		perror("Trace position");
		return true;
	}
	pa_event_t event;
	int        status;
	while ((status = pa_trace_next(trace, &event)) > 0) {
		unsigned ind = remap == 0 ? event.arena : event.arena % remap;
		if (ind >= trace->narenas) {
			trace->narenas = ind + 1;
		}
		trace->max_alignment[ind] = max_zu(
		    trace->max_alignment[ind], event.alignment);
		trace->nallocs += event.operation == PA_ALLOC;
		trace->count++;
	}
	if (status < 0) {
		fprintf(stderr, "Invalid or unsorted trace at line %zu\n",
		    trace->count + 2);
		return true;
	}
	if (fsetpos(trace->file, &pos) != 0) {
		perror("Trace read");
		return true;
	}
	if (trace->nallocs == 0) {
		fprintf(stderr, "No allocations to replay\n");
		return true;
	}
	trace->previous = trace->start;
	if (remap != 0) {
		trace->narenas = remap;
	}
	return false;
}

bool
pa_trace_open(pa_trace_t *trace, const char *path, unsigned remap) {
	trace->file = fopen(path, "r");
	if (trace->file == NULL) {
		perror(path);
		return true;
	}
	if (scan_trace(trace, remap)) {
		pa_trace_close(trace);
		return true;
	}
	return false;
}

void
pa_trace_close(pa_trace_t *trace) {
	fclose(trace->file);
}
