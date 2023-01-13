#!/bin/bash
LD_PRELOAD=/home/zwb/Documents/Proj_uzswap/uzswap/libuzsmalloc.so redis-server --save ''
# sudo perf record -F 99 -a -g -p PID
# redis-benckmark -q
# sudo perf script > out.perf
# /home/zwb/Documents/FlameGraph/stackcollapse-perf.pl out.perf > out.folded
# /home/zwb/Documents/FlameGraph/flamegraph.pl out.folded > kernel.svg