#include "test/jemalloc_test.h"

#define TEST_PREFIX "stats_prefix_test"

#ifdef _WIN32
#  define NULL_DEVICE "NUL"
#else
#  define NULL_DEVICE "/dev/null"
#endif

static unsigned nopen;
static char     opened_filename[STATS_PREFIX_LEN + 64];
static unsigned nwrite;
static bool     fail_write;
static bool     fail_close;
static char     output[4096];
static size_t   output_len;
static char     message[256];

/* Record the file name, without creating the file. */
static int
stats_open_file_intercept(const char *filename, int mode) {
	(void)mode;
	nopen++;
	malloc_snprintf(
	    opened_filename, sizeof(opened_filename), "%s", filename);
	int fd = malloc_open(NULL_DEVICE, O_WRONLY);
	assert_d_ne(fd, -1, "Unexpected malloc_open() failure");
	if (fail_close) {
		/* Writes never reach fd, so only the final close fails. */
		malloc_close(fd);
	}
	return fd;
}

/* Keep the start of the output, or fail every write. */
static ssize_t
stats_write_file_intercept(int fd, const void *buf, size_t count) {
	(void)fd;
	nwrite++;
	if (fail_write) {
		return -1;
	}
	size_t n = sizeof(output) - 1 - output_len;
	if (n > count) {
		n = count;
	}
	memcpy(&output[output_len], buf, n);
	output_len += n;
	output[output_len] = '\0';
	return (ssize_t)count;
}

static void
message_intercept(void *cbopaque, const char *s) {
	(void)cbopaque;
	size_t len = strlen(message);
	malloc_snprintf(&message[len], sizeof(message) - len, "%s", s);
}

static void
intercept_reset(bool fail_w, bool fail_c) {
	nopen = 0;
	nwrite = 0;
	fail_write = fail_w;
	fail_close = fail_c;
	output_len = 0;
	output[0] = '\0';
	message[0] = '\0';
}

TEST_BEGIN(test_stats_prefix_interval) {
	test_skip_if(!config_stats);
	test_skip_if(opt_stats_interval < 0);

	const char *prefix;
	size_t      sz = sizeof(prefix);
	expect_d_eq(mallctl("opt.stats_prefix", (void *)&prefix, &sz, NULL, 0),
	    0, "Unexpected mallctl() failure");
	expect_str_eq(prefix, TEST_PREFIX, "Unexpected opt.stats_prefix");

	intercept_reset(false, false);
	/* Allocate well past opt.stats_interval to trigger a print. */
	for (unsigned i = 0; i < 64 && nopen == 0; i++) {
		void *p = mallocx(64 << 10, 0);
		expect_ptr_not_null(p, "Unexpected mallocx() failure");
		dallocx(p, 0);
	}
	assert_u_eq(nopen, 1, "Expected one interval-triggered stats file");

	char expected[64];
	malloc_snprintf(
	    expected, sizeof(expected), TEST_PREFIX ".%d.", os_process_id());
	expect_d_eq(strncmp(opened_filename, expected, strlen(expected)), 0,
	    "Unexpected file name \"%s\"", opened_filename);
	const char *suffix = ".stats";
	size_t      len = strlen(opened_filename);
	expect_zu_gt(len, strlen(suffix), "File name too short");
	expect_str_eq(opened_filename + len - strlen(suffix), suffix,
	    "Unexpected file name \"%s\"", opened_filename);

	expect_u_gt(nwrite, 0, "Expected stats output");
	expect_ptr_not_null(strstr(output, "Begin jemalloc statistics"),
	    "Expected the stats header in the output");
}
TEST_END

static void
stats_dump_expect_error(void) {
	bool        abort_orig = opt_abort;
	write_cb_t *message_orig = malloc_message_set(message_intercept);
	opt_abort = false;
	stats_dump("");
	opt_abort = abort_orig;
	malloc_message_set(message_orig);

	expect_u_eq(nopen, 1, "Expected one stats file");
	expect_ptr_not_null(strstr(message, "failed to write stats output"),
	    "Expected an error message, got \"%s\"", message);
	expect_ptr_not_null(strstr(message, opened_filename),
	    "Expected the file name in \"%s\"", message);
}

TEST_BEGIN(test_stats_prefix_write_error) {
	intercept_reset(true, false);
	stats_dump_expect_error();
	expect_u_eq(nwrite, 1, "Expected no writes after a failed one");
}
TEST_END

TEST_BEGIN(test_stats_prefix_close_error) {
#ifdef _WIN32
	bool windows = true;
#else
	bool windows = false;
#endif
	/* The Windows CRT treats closing a bad descriptor as a fatal error. */
	test_skip_if(windows);

	intercept_reset(false, true);
	stats_dump_expect_error();
	expect_ptr_not_null(strstr(output, "Begin jemalloc statistics"),
	    "Expected the stats output to be written");
}
TEST_END

int
main(void) {
	/* Never create stats files in the build directory. */
	stats_open_file = stats_open_file_intercept;
	stats_write_file = stats_write_file_intercept;
	return test_no_reentrancy(test_stats_prefix_interval,
	    test_stats_prefix_write_error, test_stats_prefix_close_error);
}
