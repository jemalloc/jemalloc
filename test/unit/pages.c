#include "test/jemalloc_test.h"

TEST_BEGIN(test_pages_huge) {
	size_t alloc_size;
	bool   commit;
	void  *pages, *hugepage;

	alloc_size = HUGEPAGE * 2 - PAGE;
	commit = true;
	pages = pages_map(NULL, alloc_size, PAGE, &commit);
	expect_ptr_not_null(pages, "Unexpected pages_map() error");

	if (init_system_thp_mode == system_thp_mode_madvise) {
		hugepage = (void *)(ALIGNMENT_CEILING(
		    (uintptr_t)pages, HUGEPAGE));
		expect_b_ne(pages_huge(hugepage, HUGEPAGE), have_madvise_huge,
		    "Unexpected pages_huge() result");
		expect_false(pages_nohuge(hugepage, HUGEPAGE),
		    "Unexpected pages_nohuge() result");
	}

	pages_unmap(pages, alloc_size);
}
TEST_END

TEST_BEGIN(test_pages_set_thp_state_unsupported) {
	bool  commit = true;
	void *pages = pages_map(NULL, PAGE, PAGE, &commit);
	expect_ptr_not_null(pages, "Unexpected pages_map() error");

	thp_mode_t        opt_thp_orig = opt_thp;
	system_thp_mode_t system_thp_mode_orig = init_system_thp_mode;
	opt_thp = thp_mode_not_supported;
	init_system_thp_mode = system_thp_mode_not_supported;
	pages_set_thp_state(pages, PAGE);
	init_system_thp_mode = system_thp_mode_orig;
	opt_thp = opt_thp_orig;

	pages_unmap(pages, PAGE);
}
TEST_END

int
main(void) {
	return test(test_pages_huge, test_pages_set_thp_state_unsupported);
}
