#include "test/jemalloc_test.h"

TEST_BEGIN(test_runtime_version_components) {
	expect_d_eq(jemalloc_runtime_version_major(), JEMALLOC_VERSION_MAJOR,
	    "Major version mismatch");
	expect_d_eq(jemalloc_runtime_version_minor(), JEMALLOC_VERSION_MINOR,
	    "Minor version mismatch");
	expect_d_eq(jemalloc_runtime_version_bugfix(), JEMALLOC_VERSION_BUGFIX,
	    "Bugfix version mismatch");
}
TEST_END

TEST_BEGIN(test_runtime_version_string) {
	expect_str_eq(jemalloc_runtime_version(), JEMALLOC_VERSION,
	    "Version string mismatch");
}
TEST_END

TEST_BEGIN(test_runtime_version_matches_mallctl) {
	const char *mallctl_version;
	size_t      sz = sizeof(mallctl_version);

	expect_d_eq(mallctl("version", &mallctl_version, &sz, NULL, 0), 0,
	    "Unexpected mallctl(\"version\") failure");
	expect_str_eq(jemalloc_runtime_version(), mallctl_version,
	    "Runtime version should match version mallctl");
}
TEST_END

int
main(void) {
	return test(test_runtime_version_components,
	    test_runtime_version_string, test_runtime_version_matches_mallctl);
}
