#ifndef TEST_STRESS_PA_CONFIG_H
#define TEST_STRESS_PA_CONFIG_H

#include "jemalloc/internal/hpa_shard_set.h"

/*
 * Service options belong to the replay.  Running malloc_conf_init() again
 * would also reconfigure the allocator that hosts the benchmark.
 */
typedef struct {
	bool     hpa;
	bool     shard_sets;
	unsigned narenas; /* 0 infers the count from the trace. */
	hpa_shard_sets_config_t layout;
	hpa_shard_opts_t        hpa_opts;
	sec_opts_t              hpa_sec;
	sec_opts_t              pac_sec;
	size_t                  oversize_threshold;
	size_t                  calloc_madvise_threshold;
	ssize_t                 dirty_decay_ms;
	ssize_t                 muzzy_decay_ms;
	size_t                  page_size, hugepage_size;
	bool                    cache_oblivious, disable_large_size_classes;
	system_thp_mode_t       system_thp_mode;
	bool                    start_huge_if_thp_always;
	bool                    enforce_hugify;
} pa_config_t;

pa_config_t pa_config_default(void);
bool        pa_config_set(pa_config_t *cfg, const char *key, const char *value);
bool        pa_config_parse(pa_config_t *cfg, const char *opts);
bool        pa_config_load(pa_config_t *cfg, const char *path);
bool        pa_config_validate(pa_config_t *cfg);
void        pa_config_print(const pa_config_t *cfg, unsigned narenas);

#endif /* TEST_STRESS_PA_CONFIG_H */
