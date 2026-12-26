#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
#
# A kernel configuration variant passes make targets: config_check.sh
# SYM=VAL[,SYM=VAL...] <make targets...>. The tree's .config is saved, the
# symbols are set, the targets run from a clean tree, and the saved
# configuration and a clean tree come back whatever the outcome, so the gates
# after this one build as before. The gate uses it for the uniprocessor kernel
# (SMP=n, scripts/make/smp.mk) and for the USB host (conformance.mk).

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

setting=${1:?usage: config_check.sh SYM=VAL[,SYM=VAL...] <make targets...>}
shift
settings=$(echo "$setting" | tr , ' ')
# shellcheck disable=SC2086 # one argument per symbol
python3 scripts/kconfig/menuconfig.py --set $settings >/dev/null || exit 1
for one in $settings; do
	sym=${one%%=*}
	val=${one#*=}
	# autoconf.h: a bool is 1 or 0, an int its value.
	case $val in
	y) want=1 ;;
	n) want=0 ;;
	*) want=$val ;;
	esac
	if ! grep -qx "#define CONFIG_$sym $want" includes/generated/autoconf.h; then
		echo "config-check: CONFIG_$one did not reach autoconf.h" >&2
		exit 1
	fi
done
make clean >/dev/null 2>&1
if ! make "$@" </dev/null; then
	echo "config-check: FAILED with CONFIG_$setting: $*" >&2
	exit 1
fi
echo "config-check: CONFIG_$setting passes: $*"
