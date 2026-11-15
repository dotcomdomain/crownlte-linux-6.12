#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test: hw-6 touch low power and sleep-3 display power refusals together
# (integration-14 section 3). Usage: from the kernel tree.
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cc -std=gnu11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/int14-refusal-model.c
"$t/t"
