#!/bin/sh

if [ "x${enable_prof}" = "x1" ] ; then
  export MALLOC_CONF="prof:true,lg_prof_sample:0"
fi
if [ "x${enable_fill}" = "x1" ] ; then
  export MALLOC_CONF="${MALLOC_CONF:+${MALLOC_CONF},}junk:false"
fi
