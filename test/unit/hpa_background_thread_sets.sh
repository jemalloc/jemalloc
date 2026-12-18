#!/bin/sh

export MALLOC_CONF="narenas:2,max_background_threads:2,hpa_dirty_mult:0,hpa_min_purge_interval_ms:50,hpa_sec_nshards:0,experimental_hpa_start_huge_if_thp_always:false,hpa_shard_sets:true,hpa_shard_sets_nshards:2|0|3"
