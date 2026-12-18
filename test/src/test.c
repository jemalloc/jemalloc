#include "test/jemalloc_test.h"

#ifndef STDOUT_FILENO
#	define STDOUT_FILENO 1
#endif

/* Test status state. */

static unsigned      test_count = 0;
static test_status_t test_counts[test_status_count] = {0, 0, 0};
static test_status_t test_status = test_status_pass;
static const char   *test_name = "";
static const char   *selected_test_name = NULL;
static const char   *active_config_name = NULL;

/* Reentrancy testing helpers. */

#define NUM_REENTRANT_ALLOCS 20
typedef enum {
	non_reentrant = 0,
	libc_reentrant = 1,
	arena_new_reentrant = 2
} reentrancy_t;
static reentrancy_t reentrancy;

static bool libc_hook_ran = false;
static bool arena_new_hook_ran = false;

static const char *
reentrancy_t_str(reentrancy_t r) {
	switch (r) {
	case non_reentrant:
		return "non-reentrant";
	case libc_reentrant:
		return "libc-reentrant";
	case arena_new_reentrant:
		return "arena_new-reentrant";
	default:
		unreachable();
	}
}

static void
do_hook(bool *hook_ran, void (**hook)(void)) {
	*hook_ran = true;
	*hook = NULL;

	size_t alloc_size = 1;
	for (int i = 0; i < NUM_REENTRANT_ALLOCS; i++) {
		free(malloc(alloc_size));
		alloc_size *= 2;
	}
}

static void
libc_reentrancy_hook(void) {
	do_hook(&libc_hook_ran, &test_hooks_libc_hook);
}

static void
arena_new_reentrancy_hook(void) {
	do_hook(&arena_new_hook_ran, &test_hooks_arena_new_hook);
}

/* Actual test infrastructure. */
bool
test_is_reentrant() {
	return reentrancy != non_reentrant;
}

const char *
test_config_name(void) {
	return active_config_name;
}

bool
test_config_fill_supported(void) {
	return config_fill;
}

bool
test_config_prof_supported(void) {
	return config_prof;
}

bool
test_config_stats_supported(void) {
	return config_stats;
}

static bool
test_listing_configs(void) {
	const char *v = getenv("JEMALLOC_TEST_LIST_CONFIGS");
	return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static void
test_write_stdout(const char *s) {
	size_t len = strlen(s);
	if (len > 0) {
		ssize_t written = malloc_write_fd(STDOUT_FILENO, s, len);
		assert(written == (ssize_t)len);
	}
}

static void
test_validate_configs(const test_config_t *configs, size_t nconfigs,
    test_config_run_t *default_run, bool allow_null_run) {
	assert(configs != NULL);
	assert(nconfigs > 0);
	for (size_t i = 0; i < nconfigs; i++) {
		const char *name = configs[i].name;
		assert(name != NULL && name[0] != '\0');
		for (const char *p = name; *p != '\0'; p++) {
			assert(*p != ' ' && *p != '\t' && *p != '\n'
			    && *p != '\r');
		}
		for (size_t j = 0; j < i; j++) {
			assert(strcmp(configs[j].name, name) != 0);
		}
		const char *conf = configs[i].malloc_conf;
		if (conf != NULL) {
			for (const char *p = conf; *p != '\0'; p++) {
				assert(*p != '\t' && *p != '\n' && *p != '\r');
			}
		}
		if (!allow_null_run) {
			assert(configs[i].run != NULL || default_run != NULL);
		}
	}
}

static const test_config_t *
test_configs_prepare(const test_config_t *configs, size_t nconfigs,
    test_config_run_t *default_run, bool allow_null_run,
    test_status_t *r_status) {
	test_validate_configs(configs, nconfigs, default_run, allow_null_run);

	if (test_listing_configs()) {
		test_write_stdout("# jemalloc-test-configs v1\n");
		for (size_t i = 0; i < nconfigs; i++) {
			const test_config_t *c = &configs[i];
			bool ok = (c->supported == NULL) || c->supported();
			if (ok) {
				test_write_stdout("RUN\t");
				test_write_stdout(c->name);
				test_write_stdout("\t");
				if (c->malloc_conf != NULL) {
					test_write_stdout(c->malloc_conf);
				}
				test_write_stdout("\n");
			} else {
				test_write_stdout("SKIP\t");
				test_write_stdout(c->name);
				test_write_stdout("\n");
			}
		}
		*r_status = test_status_pass;
		return NULL;
	}

	const char          *wanted = getenv("JEMALLOC_TEST_CONFIG");
	const test_config_t *selected = NULL;
	if (wanted != NULL && wanted[0] != '\0') {
		for (size_t i = 0; i < nconfigs; i++) {
			if (strcmp(configs[i].name, wanted) == 0) {
				selected = &configs[i];
				break;
			}
		}
		if (selected == NULL) {
			malloc_printf(
			    "Unknown JEMALLOC_TEST_CONFIG=\"%s\"; valid:",
			    wanted);
			for (size_t i = 0; i < nconfigs; i++) {
				malloc_printf(" %s", configs[i].name);
			}
			malloc_printf("\n");
			*r_status = test_status_fail;
			return NULL;
		}
	} else {
		selected = &configs[0];
		if (nconfigs > 1
		    || (selected->malloc_conf != NULL
		        && selected->malloc_conf[0] != '\0')) {
			malloc_printf(
			    "Note: running config \"%s\" directly without"
			    " test/test.sh (config MALLOC_CONF not applied"
			    " automatically)\n",
			    selected->name);
		}
	}

	active_config_name = selected->name;
	if (selected->supported != NULL && !selected->supported()) {
		malloc_printf(
		    "Config \"%s\" skipped (unsupported)\n", selected->name);
		*r_status = test_status_skip;
		return NULL;
	}

	return selected;
}

test_status_t
test_configs(const test_config_t *configs, size_t nconfigs,
    test_config_run_t *default_run) {
	test_status_t        status;
	const test_config_t *selected = test_configs_prepare(
	    configs, nconfigs, default_run, /* allow_null_run */ false,
	    &status);
	if (selected == NULL) {
		return status;
	}

	test_config_run_t *fn = (selected->run != NULL) ? selected->run
	                                                : default_run;
	return fn();
}

JEMALLOC_FORMAT_PRINTF(1, 2)
void
test_skip(const char *format, ...) {
	va_list ap;

	va_start(ap, format);
	malloc_vcprintf(NULL, NULL, format, ap);
	va_end(ap);
	malloc_printf("\n");
	test_status = test_status_skip;
}

JEMALLOC_FORMAT_PRINTF(1, 2)
void
test_fail(const char *format, ...) {
	va_list ap;

	va_start(ap, format);
	malloc_vcprintf(NULL, NULL, format, ap);
	va_end(ap);
	malloc_printf("\n");
	test_status = test_status_fail;
}

static const char *
test_status_string(test_status_t current_status) {
	switch (current_status) {
	case test_status_pass:
		return "pass";
	case test_status_skip:
		return "skip";
	case test_status_fail:
		return "fail";
	default:
		not_reached();
	}
}

bool
p_test_init(const char *name) {
	if (selected_test_name != NULL && strcmp(selected_test_name, name)) {
		/* skip test */
		return true;
	}

	test_count++;
	test_status = test_status_pass;
	test_name = name;

	return false;
}

void
p_test_fini(bool skip_test) {
	if (skip_test) {
		return;
	}

	test_counts[test_status]++;
	if (active_config_name != NULL) {
		malloc_printf("%s [%s] (%s): %s\n", test_name,
		    active_config_name, reentrancy_t_str(reentrancy),
		    test_status_string(test_status));
	} else {
		malloc_printf("%s (%s): %s\n", test_name,
		    reentrancy_t_str(reentrancy),
		    test_status_string(test_status));
	}
}

static test_status_t
p_test_impl(bool do_malloc_init, bool do_reentrant, test_t *t, va_list ap) {
	if (test_listing_configs()) {
		return test_status_pass;
	}

	selected_test_name = getenv("JEMALLOC_TEST_NAME");

	test_status_t ret;

	if (do_malloc_init) {
		/*
		 * Make sure initialization occurs prior to running tests.
		 * Tests are special because they may use internal facilities
		 * prior to triggering initialization as a side effect of
		 * calling into the public API.
		 */
		if (nallocx(1, 0) == 0) {
			malloc_printf("Initialization error");
			return test_status_fail;
		}
	}

	ret = test_status_pass;
	for (; t != NULL; t = va_arg(ap, test_t *)) {
		/* Non-reentrant run. */
		reentrancy = non_reentrant;
		test_hooks_arena_new_hook = test_hooks_libc_hook = NULL;
		test_hooks_safety_check_abort = NULL;
		t();
		if (test_status > ret) {
			ret = test_status;
		}
		/* Reentrant run. */
		if (do_reentrant) {
			reentrancy = libc_reentrant;
			test_hooks_arena_new_hook = NULL;
			test_hooks_safety_check_abort = NULL;
			test_hooks_libc_hook = &libc_reentrancy_hook;
			t();
			if (test_status > ret) {
				ret = test_status;
			}

			reentrancy = arena_new_reentrant;
			test_hooks_libc_hook = NULL;
			test_hooks_safety_check_abort = NULL;
			test_hooks_arena_new_hook = &arena_new_reentrancy_hook;
			t();
			if (test_status > ret) {
				ret = test_status;
			}
		}
	}

	bool colored = test_counts[test_status_fail] != 0
	    && isatty(STDERR_FILENO);
	const char *color_start = colored ? "\033[1;31m" : "";
	const char *color_end = colored ? "\033[0m" : "";
	malloc_printf("%s--- %s: %u/%u, %s: %u/%u, %s: %u/%u ---\n%s",
	    color_start, test_status_string(test_status_pass),
	    test_counts[test_status_pass], test_count,
	    test_status_string(test_status_skip), test_counts[test_status_skip],
	    test_count, test_status_string(test_status_fail),
	    test_counts[test_status_fail], test_count, color_end);

	return ret;
}

test_status_t
p_test(test_t *t, ...) {
	test_status_t ret;
	va_list       ap;

	ret = test_status_pass;
	va_start(ap, t);
	ret = p_test_impl(true, true, t, ap);
	va_end(ap);

	return ret;
}

test_status_t
p_test_no_reentrancy(test_t *t, ...) {
	test_status_t ret;
	va_list       ap;

	ret = test_status_pass;
	va_start(ap, t);
	ret = p_test_impl(true, false, t, ap);
	va_end(ap);

	return ret;
}

test_status_t
p_test_no_malloc_init(test_t *t, ...) {
	test_status_t ret;
	va_list       ap;

	ret = test_status_pass;
	va_start(ap, t);
	/*
	 * We also omit reentrancy from bootstrapping tests, since we don't
	 * (yet) care about general reentrancy during bootstrapping.
	 */
	ret = p_test_impl(false, false, t, ap);
	va_end(ap);

	return ret;
}

static test_status_t
p_test_with_conf_impl(bool do_malloc_init, bool do_reentrant,
    const char *malloc_conf, test_config_supported_t *supported, test_t *t,
    va_list ap) {
	test_config_t cfg;
	cfg.name = "default";
	cfg.malloc_conf = malloc_conf;
	cfg.supported = supported;
	cfg.run = NULL;

	test_status_t status;
	if (test_configs_prepare(
	        &cfg, 1, NULL, /* allow_null_run */ true, &status)
	    == NULL) {
		return status;
	}

	return p_test_impl(do_malloc_init, do_reentrant, t, ap);
}

test_status_t
p_test_with_conf(const char *malloc_conf, test_config_supported_t *supported,
    test_t *t, ...) {
	va_list ap;
	va_start(ap, t);
	test_status_t ret = p_test_with_conf_impl(
	    true, true, malloc_conf, supported, t, ap);
	va_end(ap);
	return ret;
}

test_status_t
p_test_no_reentrancy_with_conf(const char *malloc_conf,
    test_config_supported_t *supported, test_t *t, ...) {
	va_list ap;
	va_start(ap, t);
	test_status_t ret = p_test_with_conf_impl(
	    true, false, malloc_conf, supported, t, ap);
	va_end(ap);
	return ret;
}

void
p_test_fail(bool may_abort, const char *prefix, const char *message) {
	bool colored = test_counts[test_status_fail] != 0
	    && isatty(STDERR_FILENO);
	const char *color_start = colored ? "\033[1;31m" : "";
	const char *color_end = colored ? "\033[0m" : "";
	if (active_config_name != NULL) {
		malloc_cprintf(NULL, NULL, "%s[%s] %s%s\n%s", color_start,
		    active_config_name, prefix, message, color_end);
	} else {
		malloc_cprintf(NULL, NULL, "%s%s%s\n%s", color_start, prefix,
		    message, color_end);
	}
	test_status = test_status_fail;
	if (may_abort) {
		abort();
	}
}
