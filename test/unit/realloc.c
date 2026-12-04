#include "test/jemalloc_test.h"

/*
 * Every pair of size classes up to the first large one.  The volume also makes
 * thread events fall due inside reallocs, exercising the fallbacks.
 */
TEST_BEGIN(test_realloc_classes) {
	tsd_t *tsd = tsd_fetch();
	for (szind_t i = 0; i <= SC_NBINS; i++) {
		for (szind_t j = 0; j <= SC_NBINS; j++) {
			size_t old_usize = sz_index2size(i);
			size_t usize = sz_index2size(j);
			char  *p = malloc(old_usize);
			assert_ptr_not_null(p, "Unexpected malloc() failure");
			memset(p, (int)i + 1, old_usize);
			uint64_t allocated = tsd_thread_allocated_get(tsd);
			uint64_t deallocated = tsd_thread_deallocated_get(tsd);

			char *q = j % 2 == 0 ? realloc(p, usize - 1)
			                     : rallocx(p, usize - 1, 0);
			assert_ptr_not_null(
			    q, "Unexpected reallocation failure");
			expect_zu_eq(malloc_usable_size(q), usize,
			    "Wrong usable size for %zu -> %zu", old_usize,
			    usize);
			if (i == j && i < SC_NBINS && !opt_prof) {
				expect_ptr_eq(p, q, "Same size class moved");
			}
			size_t n = old_usize < usize ? old_usize : usize;
			expect_true(q[0] == (char)(i + 1) && q[n - 1] == q[0],
			    "Wrong contents for %zu -> %zu", old_usize, usize);
			expect_u64_eq(tsd_thread_allocated_get(tsd),
			    allocated + usize, "Wrong thread.allocated");
			expect_u64_eq(tsd_thread_deallocated_get(tsd),
			    deallocated + old_usize,
			    "Wrong thread.deallocated");
			free(q);
		}
	}
}
TEST_END

int
main(void) {
	return test_no_reentrancy(test_realloc_classes);
}
