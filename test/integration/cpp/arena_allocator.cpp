#include <vector>

#define JEMALLOC_ENABLE_ARENA_ALLOCATOR
#include "test/jemalloc_test.h"

TEST_BEGIN(test_arena_allocator) {
	unsigned arena;
	size_t   sz = sizeof(arena);
	assert_d_eq(mallctl("arenas.create", &arena, &sz, nullptr, 0), 0,
	    "Failed to create arena");
	{
		struct alignas(64) item {
			int value;
		};
		jemalloc::arena_allocator<int>  alloc(arena);
		jemalloc::arena_allocator<item> rebound(alloc);
		expect_true(alloc == rebound, "Rebinding changed the arena");
		std::vector<item, decltype(rebound)> items(rebound);
		items.push_back({42});
		items.reserve(items.capacity() + 1);
		expect_d_eq(items.front().value, 42, "Lost value on growth");
		void *ptr = items.data();
		expect_zu_eq(
		    (uintptr_t)ptr % alignof(item), 0, "Incorrect alignment");
		unsigned actual;
		sz = sizeof(actual);
		assert_d_eq(
		    mallctl("arenas.lookup", &actual, &sz, &ptr, sizeof(ptr)),
		    0, "Failed to look up arena");
		expect_u_eq(actual, arena, "Used the wrong arena");
	}
	char cmd[64];
	malloc_snprintf(cmd, sizeof(cmd), "arena.%u.destroy", arena);
	expect_d_eq(mallctl(cmd, nullptr, nullptr, nullptr, 0), 0,
	    "Failed to destroy arena");
}
TEST_END

int
main() {
	return test(test_arena_allocator);
}
