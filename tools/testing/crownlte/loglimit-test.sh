#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of include/soc/samsung/crownlte_loglimit.h (integration-8 r1).
# Usage: tools/testing/crownlte/loglimit-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/linux"
# minimal single-threaded shims for the kernel headers the helper includes
cat > "$t/linux/atomic.h" <<'EOF'
typedef struct { int counter; } atomic_t;
typedef struct { long long counter; } atomic64_t;
#define ATOMIC_INIT(i) { (i) }
#define ATOMIC64_INIT(i) { (i) }
static inline int atomic_inc_return(atomic_t *v) { return ++v->counter; }
static inline int atomic_read(const atomic_t *v) { return v->counter; }
static inline long long atomic64_read(const atomic64_t *v) { return v->counter; }
static inline long long atomic64_cmpxchg(atomic64_t *v, long long o, long long n)
{ long long r = v->counter; if (r == o) v->counter = n; return r; }
EOF
cat > "$t/linux/ktime.h" <<'EOF'
typedef long long s64;
static inline long long ktime_get_mono_fast_ns(void) { return fake_now_ns; }
EOF
cat > "$t/linux/printk.h" <<'EOF'
#include <stdbool.h>
#define pr_info(...) do { summaries++; snprintf(last_summary, sizeof(last_summary), __VA_ARGS__); } while (0)
EOF
: > "$t/linux/timekeeping.h"
cat > "$t/linux/time64.h" <<'EOF'
#define NSEC_PER_SEC 1000000000LL
EOF
gcc -Wall -Werror -fsanitize=address,undefined -g -I"$t" -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/loglimit-test.c
"$t/t"
