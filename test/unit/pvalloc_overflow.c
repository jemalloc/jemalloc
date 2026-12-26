#include "test/jemalloc_test.h"

/*
 * pvalloc(size) rounds size up to a page multiple. For sizes within a page
 * of SIZE_MAX the rounded value wraps to 0, and jemalloc then returns the
 * smallest allocation instead of failing. glibc and mimalloc return NULL.
 *
 * pvalloc is only exported where configure finds it, so the test is compiled
 * only in that case (Windows builds do not have it).
 */
#ifdef JEMALLOC_OVERRIDE_PVALLOC
TEST_BEGIN(test_pvalloc_near_size_max) {
	size_t sizes[] = {
		SIZE_MAX,
		SIZE_MAX - 1,
		SIZE_MAX - 100,
		SIZE_MAX - PAGE + 2,
	};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		void *p = pvalloc(sizes[i]);
		expect_ptr_null(p, "pvalloc(%zu) should return NULL", sizes[i]);
		if (p != NULL) {
			free(p);
		}
	}
}
TEST_END

int
main(void) {
	return test(test_pvalloc_near_size_max);
}
#else
int
main(void) {
	return 0;
}
#endif
