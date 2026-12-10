#!/bin/sh
set -e -u
cc="clang"
warn_flags="-Wall -Wextra -Wpedantic -Wshadow -Wenum-conversion -Wassign-enum -Wno-gnu-zero-variadic-macro-arguments -Wno-gnu-statement-expression-from-macro-expansion -Wno-c2y-extensions -Wno-unused-variable -Wno-unused-function"
library_flags="-I/usr/include/pipewire-0.3 -I/usr/include/spa-0.2 -D_REENTRANT -pthread -fno-strict-aliasing -fno-strict-overflow -lpipewire-0.3 -lsystemd -lavutil -lavcodec -lavformat -lavfilter"
common_flags="-std=c23 -march=native -flto=thin"
opt_debug_flag="-O0"
opt_flag="-O3"

out_binary="instant-replay"
files="instant-replay.c"
build_type="${1-debug}"

if [ "$build_type" = "debug" ]; then
  $cc -g $common_flags $opt_debug_flag $warn_flags $library_flags -o $out_binary $files
elif [ "$build_type" = "asan" ]; then
  $cc -g $common_flags $opt_debug_flag -fsanitize=undefined -fsanitize=address $warn_flags $library_flags -o $out_binary $files
else
  $cc $common_flags $opt_flag $warn_flags $library_flags -o $out_binary $files
fi
