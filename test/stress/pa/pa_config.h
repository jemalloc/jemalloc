#ifndef TEST_STRESS_PA_CONFIG_H
#define TEST_STRESS_PA_CONFIG_H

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
	ssize_t                 dirty_decay_ms;
	ssize_t                 muzzy_decay_ms;
	size_t                  page_size, hugepage_size;
	bool                    cache_oblivious, disable_large_size_classes;
	system_thp_mode_t       system_thp_mode;
	bool                    start_huge_if_thp_always;
	bool                    enforce_hugify;
} pa_config_t;

static pa_config_t
pa_config_default(void) {
	return (pa_config_t){
	    .hpa = true,
	    .hpa_opts = HPA_SHARD_OPTS_DEFAULT,
	    .hpa_sec = HPA_SEC_OPTS_DEFAULT,
	    .pac_sec = PAC_SEC_OPTS_DEFAULT,
	    .oversize_threshold = OVERSIZE_THRESHOLD_DEFAULT,
	    .dirty_decay_ms = DIRTY_DECAY_MS_DEFAULT,
	    .muzzy_decay_ms = MUZZY_DECAY_MS_DEFAULT,
	    .page_size = PAGE,
	    .hugepage_size = HUGEPAGE,
	    .disable_large_size_classes = sz_large_size_classes_disabled(),
	    .cache_oblivious = sz_large_pad != 0,
	    .system_thp_mode = system_thp_mode_madvise,
	    .start_huge_if_thp_always = true,
	};
}

static bool
pa_config_option(
    pa_config_t *cfg, const char *k, size_t klen, const char *v, size_t vlen) {
#define MATCH(name) (klen == sizeof(name) - 1 && memcmp(k, name, klen) == 0)
	if (vlen == 0) {
		return true;
	}
#define BOOLEAN(name, field)                                                   \
	if (MATCH(name)) {                                                     \
		return conf_handle_bool(v, vlen, &cfg->field);                 \
	}
	BOOLEAN("hpa", hpa)
	BOOLEAN("hpa_shard_sets", shard_sets)
	BOOLEAN("cache_oblivious", cache_oblivious)
	BOOLEAN("disable_large_size_classes", disable_large_size_classes)
	BOOLEAN("hpa_hugify_sync", hpa_opts.hugify_sync)
	BOOLEAN("experimental_hpa_start_huge_if_thp_always",
	    start_huge_if_thp_always)
	BOOLEAN("experimental_hpa_enforce_hugify", enforce_hugify)
#undef BOOLEAN
	if (MATCH("hpa_shard_sets_nshards")) {
		return conf_parse_hpa_shard_sets_nshards(v, vlen, &cfg->layout);
	}
	if (MATCH("hpa_hugify_style") || MATCH("system_thp_mode")) {
		bool               system = MATCH("system_thp_mode");
		const char *const *names = system ? system_thp_mode_names
		                                  : hpa_hugify_style_names;
		unsigned limit = system ? system_thp_mode_not_supported
		                        : hpa_hugify_style_limit;
		for (unsigned i = 0; i < limit; i++) {
			if (strlen(names[i]) == vlen
			    && memcmp(names[i], v, vlen) == 0) {
				if (system) {
					cfg->system_thp_mode =
					    (system_thp_mode_t)i;
				} else {
					cfg->hpa_opts.hugify_style =
					    (hpa_hugify_style_t)i;
				}
				return false;
			}
		}
		return true;
	}
	char *end;
	if (MATCH("hpa_dirty_mult")) {
		if (vlen == 2 && memcmp(v, "-1", 2) == 0) {
			cfg->hpa_opts.dirty_mult = (fxp_t)-1;
			return false;
		}
		return fxp_parse(&cfg->hpa_opts.dirty_mult, v, &end)
		    || end != v + vlen
		    || cfg->hpa_opts.dirty_mult > FXP_INIT_INT(1);
	}
	if (MATCH("hpa_hugification_threshold_ratio")
	    || MATCH("hpa_purge_threshold_ratio")) {
		fxp_t ratio;
		if (fxp_parse(&ratio, v, &end) || end != v + vlen
		    || ratio > FXP_INIT_INT(1)) {
			return true;
		}
		size_t *threshold = MATCH("hpa_purge_threshold_ratio")
		    ? &cfg->hpa_opts.purge_threshold
		    : &cfg->hpa_opts.hugification_threshold;
		*threshold = fxp_mul_frac(HUGEPAGE, ratio);
		return false;
	}

	errno = 0;
	intmax_t n = strtoimax(v, &end, 0);
	if (errno != 0 || end != v + vlen) {
		return true;
	}
	if (MATCH("narenas")) {
		if (n < 1 || n >= MALLOCX_ARENA_LIMIT) {
			return true;
		}
		cfg->narenas = (unsigned)n;
		return false;
	}
#define NUMBER(name, field, low, high)                                         \
	if (MATCH(name)) {                                                     \
		if (n < (intmax_t)(low) || n > (intmax_t)(high)) {             \
			return true;                                           \
		}                                                              \
		cfg->field = n;                                                \
		return false;                                                  \
	}
	NUMBER("page_size", page_size, 1, SSIZE_MAX)
	NUMBER("hugepage_size", hugepage_size, 1, SSIZE_MAX)
	NUMBER("hpa_slab_max_alloc", hpa_opts.slab_max_alloc, PAGE, HUGEPAGE)
	NUMBER("hpa_hugification_threshold", hpa_opts.hugification_threshold,
	    PAGE, HUGEPAGE)
	NUMBER("hpa_purge_threshold", hpa_opts.purge_threshold, PAGE, HUGEPAGE)
	NUMBER("hpa_hugify_delay_ms", hpa_opts.hugify_delay_ms, 0, INTMAX_MAX)
	NUMBER("hpa_min_purge_interval_ms", hpa_opts.min_purge_interval_ms, 0,
	    INTMAX_MAX)
	NUMBER("hpa_sec_nshards", hpa_sec.nshards, 0, UINT8_MAX)
	NUMBER("hpa_sec_max_alloc", hpa_sec.max_alloc, PAGE,
	    USIZE_GROW_SLOW_THRESHOLD)
	NUMBER("hpa_sec_max_bytes", hpa_sec.max_bytes,
	    SEC_OPTS_MAX_BYTES_DEFAULT, SSIZE_MAX)
	NUMBER("experimental_pac_sec_nshards", pac_sec.nshards, 0, UINT8_MAX)
	NUMBER("experimental_pac_sec_max_alloc", pac_sec.max_alloc, PAGE,
	    USIZE_GROW_SLOW_THRESHOLD)
	NUMBER("experimental_pac_sec_max_bytes", pac_sec.max_bytes,
	    SEC_OPTS_MAX_BYTES_DEFAULT, SSIZE_MAX)
	NUMBER("oversize_threshold", oversize_threshold, 0, SC_LARGE_MAXCLASS)
	NUMBER("dirty_decay_ms", dirty_decay_ms, -1, SSIZE_MAX)
	NUMBER("muzzy_decay_ms", muzzy_decay_ms, -1, SSIZE_MAX)
#undef NUMBER
#undef MATCH
	return true;
}

static bool
pa_config_set(pa_config_t *cfg, const char *key, const char *value) {
	if (pa_config_option(cfg, key, strlen(key), value, strlen(value))) {
		fprintf(stderr, "Invalid PA option %s:%s\n", key, value);
		return true;
	}
	return false;
}

static bool
pa_config_parse(pa_config_t *cfg, const char *opts) {
	if (*opts == '\0' || opts[strlen(opts) - 1] == ',') {
		fprintf(stderr, "Empty PA option in '%s'\n", opts);
		return true;
	}
	while (*opts != '\0') {
		const char *k, *v;
		size_t      klen, vlen;
		if (conf_next(&opts, &k, &klen, &v, &vlen)) {
			return true;
		}
		if (pa_config_option(cfg, k, klen, v, vlen)) {
			fprintf(stderr, "Invalid PA option %.*s:%.*s\n",
			    (int)klen, k, (int)vlen, v);
			return true;
		}
	}
	return false;
}

static bool
pa_config_load(pa_config_t *cfg, const char *path) {
	FILE *file = fopen(path, "r");
	if (file == NULL) {
		perror(path);
		return true;
	}
	char     buf[4096];
	unsigned line = 0;
	bool     error = false;
	while (fgets(buf, sizeof(buf), file) != NULL) {
		line++;
		if (strchr(buf, '\n') == NULL && !feof(file)) {
			fprintf(stderr, "%s:%u: line too long\n", path, line);
			error = true;
			break;
		}
		char  *opts = buf + strspn(buf, " \t");
		size_t len = strcspn(opts, "#\r\n");
		while (len > 0
		    && (opts[len - 1] == ' ' || opts[len - 1] == '\t')) {
			len--;
		}
		opts[len] = '\0';
		if (len != 0 && pa_config_parse(cfg, opts)) {
			fprintf(stderr, "Error in %s at line %u\n", path, line);
			error = true;
			break;
		}
	}
	if (ferror(file)) {
		perror(path);
		error = true;
	}
	fclose(file);
	return error;
}

static bool
pa_config_validate(pa_config_t *cfg) {
	if (cfg->page_size != PAGE || cfg->hugepage_size != HUGEPAGE
	    || cfg->cache_oblivious != (sz_large_pad != 0)
	    || cfg->disable_large_size_classes
	        != sz_large_size_classes_disabled()) {
		fprintf(stderr,
		    "Replay requires page_size:%zu,hugepage_size:%zu,"
		    "cache_oblivious:%s,disable_large_size_classes:%s\n",
		    PAGE, HUGEPAGE, sz_large_pad == 0 ? "false" : "true",
		    sz_large_size_classes_disabled() ? "true" : "false");
		return true;
	}
	if (!decay_ms_valid(cfg->dirty_decay_ms)
	    || !decay_ms_valid(cfg->muzzy_decay_ms)) {
		fprintf(stderr, "Invalid PAC decay time\n");
		return true;
	}
	if (cfg->oversize_threshold < SC_LARGE_MINCLASS) {
		cfg->oversize_threshold = SC_LARGE_MAXCLASS + PAGE;
	}
	if (!cfg->hpa) {
		cfg->shard_sets = false;
		return false;
	}
	if (!hpa_supported()) {
		fprintf(stderr, "HPA unavailable on this system\n");
		return true;
	}
	if (cfg->hpa_opts.hugify_style == hpa_hugify_style_auto) {
		cfg->hpa_opts.hugify_style = cfg->system_thp_mode
		        == system_thp_mode_madvise
		    ? hpa_hugify_style_lazy
		    : hpa_hugify_style_none;
	}
	if (cfg->shard_sets
	    && hpa_shard_sets_config_validate(
	        &cfg->layout, cfg->hpa_opts.slab_max_alloc)) {
		fprintf(stderr, "Invalid or missing hpa_shard_sets_nshards\n");
		return true;
	}
	return false;
}

static void
pa_config_print(const pa_config_t *cfg, unsigned narenas) {
	const hpa_shard_opts_t *opt = &cfg->hpa_opts;
	char                    dirty[FXP_BUF_SIZE];
	fxp_print(opt->dirty_mult, dirty);
	printf(
	    "page_size:%zu,hugepage_size:%zu,cache_oblivious:%s,disable_large_size_classes:%s\n"
	    "system_thp_mode:%s,narenas:%u,"
	    "oversize_threshold:%zu,dirty_decay_ms:%zd,muzzy_decay_ms:%zd\n",
	    PAGE, HUGEPAGE, cfg->cache_oblivious ? "true" : "false",
	    cfg->disable_large_size_classes ? "true" : "false",
	    system_thp_mode_names[cfg->system_thp_mode],
	    cfg->narenas == 0 ? narenas : cfg->narenas,
	    cfg->oversize_threshold > SC_LARGE_MAXCLASS
	        ? 0
	        : cfg->oversize_threshold,
	    cfg->dirty_decay_ms, cfg->muzzy_decay_ms);
	printf(
	    "hpa:%s,hpa_shard_sets:%s,hpa_slab_max_alloc:%zu,"
	    "hpa_hugify_style:%s,hpa_hugify_sync:%s,hpa_dirty_mult:%s,"
	    "hpa_hugification_threshold:%zu,hpa_purge_threshold:%zu,"
	    "hpa_hugify_delay_ms:%" PRIu64 ",hpa_min_purge_interval_ms:%" PRIu64
	    "\n",
	    cfg->hpa ? "true" : "false", cfg->shard_sets ? "true" : "false",
	    opt->slab_max_alloc, hpa_hugify_style_names[opt->hugify_style],
	    opt->hugify_sync ? "true" : "false",
	    opt->dirty_mult == (fxp_t)-1 ? "-1" : dirty,
	    opt->hugification_threshold, opt->purge_threshold,
	    opt->hugify_delay_ms, opt->min_purge_interval_ms);
	printf(
	    "experimental_hpa_start_huge_if_thp_always:%s,experimental_hpa_enforce_hugify:%s\n"
	    "hpa_sec_nshards:%zu,hpa_sec_max_alloc:%zu,hpa_sec_max_bytes:%zu\n"
	    "experimental_pac_sec_nshards:%zu,experimental_pac_sec_max_alloc:%zu,"
	    "experimental_pac_sec_max_bytes:%zu\n",
	    cfg->start_huge_if_thp_always ? "true" : "false",
	    cfg->enforce_hugify ? "true" : "false", cfg->hpa_sec.nshards,
	    cfg->hpa_sec.max_alloc, cfg->hpa_sec.max_bytes,
	    cfg->pac_sec.nshards, cfg->pac_sec.max_alloc,
	    cfg->pac_sec.max_bytes);
}

#endif /* TEST_STRESS_PA_CONFIG_H */
