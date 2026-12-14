#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
#
# SMP stage proofs (Documentation/ai_driven_dev/smp-scheduler-design.md): the
# CONFIG_SMP=y kernel passes the make targets given as arguments (S1: it
# builds and boots; S2: on several CPUs, every AP online, scripts/make/smp.mk).
# The tree's .config is saved, SMP is switched on, the targets
# run from a clean tree, and the saved configuration and a clean tree come
# back whatever the outcome, so the gates after this one build as before.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

save=.config.smp-check-save
had_config=0
if [ -f .config ]; then
	cp .config "$save" || exit 1
	had_config=1
fi

restore()
{
	if [ "$had_config" = 1 ]; then
		mv -f "$save" .config
		python3 scripts/kconfig/menuconfig.py --sync >/dev/null
	else
		rm -f .config includes/generated/autoconf.h
	fi
	make clean >/dev/null 2>&1
}
trap restore EXIT

python3 scripts/kconfig/menuconfig.py --set SMP=y >/dev/null || exit 1
if ! grep -q '^#define CONFIG_SMP 1$' includes/generated/autoconf.h; then
	echo "smp-config-check: CONFIG_SMP=y did not reach autoconf.h" >&2
	exit 1
fi

make clean >/dev/null 2>&1
if ! make "$@" </dev/null; then
	echo "smp-config-check: FAILED with CONFIG_SMP=y: $*" >&2
	exit 1
fi
echo "smp-config-check: CONFIG_SMP=y passes: $*"
