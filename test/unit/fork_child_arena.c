#include "test/jemalloc_test.h"

#ifndef _WIN32
#	include <sys/wait.h>

static bool
option_active(void) {
	return opt_experimental_fork_child_arena
	    && !(have_percpu_arena && PERCPU_ARENA_ENABLED(opt_percpu_arena));
}

static unsigned
thread_arena(void) {
	unsigned ind;
	size_t   sz = sizeof(ind);
	assert_d_eq(mallctl("thread.arena", (void *)&ind, &sz, NULL, 0), 0,
	    "Unexpected mallctl() failure");
	return ind;
}

static unsigned
arena_of(void *p) {
	unsigned ind;
	size_t   sz = sizeof(ind);
	assert_d_eq(mallctl("arenas.lookup", (void *)&ind, &sz, (void *)&p,
	                sizeof(p)),
	    0, "Unexpected mallctl() failure");
	return ind;
}

static unsigned
arena_create(void) {
	unsigned ind;
	size_t   sz = sizeof(ind);
	assert_d_eq(mallctl("arenas.create", (void *)&ind, &sz, NULL, 0), 0,
	    "Unexpected mallctl() failure");
	return ind;
}

static void
run_in_child(void (*fn)(void *), void *arg) {
	pid_t pid = fork();
	assert_d_ne(pid, -1, "Unexpected fork() failure");
	if (pid == 0) {
		fn(arg);
		_exit(0);
	}
	int status;
	assert_d_eq(waitpid(pid, &status, 0), pid, "Unexpected waitpid() failure");
	assert_true(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "Child failed with status %d", status);
}

static void
child_moves(void *arg) {
	unsigned parent_ind = *(unsigned *)arg;
	unsigned ind = thread_arena();
	if (!option_active()) {
		if (!opt_experimental_fork_child_arena) {
			assert_u_eq(
			    ind, parent_ind, "Arena should be unchanged");
		}
		return;
	}
	assert_u_ne(ind, parent_ind, "Child should have its own arena");
	assert_u_ge(ind, manual_arena_base, "Child arena should be new");
	void *p[200];
	for (size_t i = 0; i < ARRAY_SIZE(p); i++) {
		p[i] = malloc(i * 97 + 1);
		assert_ptr_not_null(p[i], "Unexpected malloc() failure");
		assert_u_eq(arena_of(p[i]), ind, "Unexpected arena");
	}
	for (size_t i = 0; i < ARRAY_SIZE(p); i++) {
		free(p[i]);
	}
	assert_u_gt(arena_create(), ind, "Arena index should not be reused");
	assert_u_eq(thread_arena(), ind, "Arena should be unchanged");
}

static void *
thd_check(void *arg) {
	void    *p = mallocx(64, MALLOCX_TCACHE_NONE);
	arena_t *arena = arena_get(tsdn_fetch(), arena_of(p), false);
	assert_false(arena->inherited, "Thread should avoid inherited arenas");
	assert_u_eq(thread_arena(), arena_ind_get(arena), "Unexpected arena");
	dallocx(p, MALLOCX_TCACHE_NONE);
	return NULL;
}

static void *
thd_alloc(void *arg) {
	void *p = malloc(64);
	assert_ptr_not_null(p, "Unexpected malloc() failure");
	free(p);
	return NULL;
}

static void
child_threads(void *arg) {
	thd_t thds[8];
	for (size_t i = 0; i < ARRAY_SIZE(thds); i++) {
		thd_create(&thds[i], thd_check, NULL);
	}
	for (size_t i = 0; i < ARRAY_SIZE(thds); i++) {
		thd_join(thds[i], NULL);
	}
}

static void
child_forks(void *arg) {
	unsigned ind = thread_arena();
	child_moves(arg);
	run_in_child(child_moves, &ind);
	run_in_child(child_threads, NULL);
}

static void
child_frees_inherited(void *arg) {
	void **p = (void **)arg;
	for (size_t i = 0; i < 1000; i++) {
		free(p[i]);
	}
	free(malloc(1));
}

static void
child_stays(void *arg) {
	assert_u_eq(thread_arena(), *(unsigned *)arg,
	    "A manually chosen arena should be kept");
}

static void
child_destroys(void *arg) {
	unsigned ind = thread_arena();
	unsigned other = arena_create();
	size_t   mib[3];
	size_t   miblen = ARRAY_SIZE(mib);
	if (tcache_available(tsd_fetch())) {
		assert_d_eq(mallctl("thread.tcache.flush", NULL, NULL, NULL, 0),
		    0, "Unexpected mallctl() failure");
	}
	assert_d_eq(mallctl("thread.arena", NULL, NULL, (void *)&other,
	                sizeof(other)),
	    0, "Unexpected mallctl() failure");
	assert_d_eq(mallctlnametomib("arena.0.destroy", mib, &miblen), 0,
	    "Unexpected mallctlnametomib() failure");
	mib[1] = ind;
	assert_d_eq(mallctlbymib(mib, miblen, NULL, NULL, NULL, 0), 0,
	    "Unexpected mallctlbymib() failure");
	thd_t thd;
	thd_create(&thd, thd_alloc, NULL);
	thd_join(thd, NULL);
}
#endif

TEST_BEGIN(test_child_arena) {
#ifndef _WIN32
	free(malloc(1));
	unsigned ind = arena_ind_get(arena_choose(tsd_fetch(), NULL));
	run_in_child(child_moves, &ind);
	if (option_active()) {
		assert_u_eq(thread_arena(), ind, "Parent should be unchanged");
	}
	run_in_child(child_moves, &ind);
	run_in_child(child_forks, &ind);
#else
	test_skip("fork(2) is irrelevant to Windows");
#endif
}
TEST_END

TEST_BEGIN(test_child_threads) {
#ifndef _WIN32
	test_skip_if(!option_active());
	run_in_child(child_threads, NULL);
	run_in_child(child_destroys, NULL);
#else
	test_skip("fork(2) is irrelevant to Windows");
#endif
}
TEST_END

TEST_BEGIN(test_child_frees_inherited) {
#ifndef _WIN32
	void *p[1000];
	for (size_t i = 0; i < ARRAY_SIZE(p); i++) {
		p[i] = malloc(i * 31 + 1);
		assert_ptr_not_null(p[i], "Unexpected malloc() failure");
	}
	run_in_child(child_frees_inherited, p);
	for (size_t i = 0; i < ARRAY_SIZE(p); i++) {
		free(p[i]);
	}
#else
	test_skip("fork(2) is irrelevant to Windows");
#endif
}
TEST_END

TEST_BEGIN(test_child_keeps_manual_arena) {
#ifndef _WIN32
	unsigned old = thread_arena();
	unsigned ind = arena_create();
	assert_d_eq(mallctl("thread.arena", NULL, NULL, (void *)&ind,
	                sizeof(ind)),
	    0, "Unexpected mallctl() failure");
	run_in_child(child_stays, &ind);
	assert_d_eq(mallctl("thread.arena", NULL, NULL, (void *)&old,
	                sizeof(old)),
	    0, "Unexpected mallctl() failure");
#else
	test_skip("fork(2) is irrelevant to Windows");
#endif
}
TEST_END

int
main(void) {
	return test_no_reentrancy(test_child_arena, test_child_threads,
	    test_child_frees_inherited, test_child_keeps_manual_arena);
}
