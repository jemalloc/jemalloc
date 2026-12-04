#!/bin/sh

export MALLOC_CONF="abort_conf:false,hpa_shard_sets:true,hpa_shard_sets_nshards:0|3"
