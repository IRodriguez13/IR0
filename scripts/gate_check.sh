#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Run the gate battery on a branch tip and report whether it may be integrated
# into dev. It only tests and reports: it never merges, pushes or deletes
# branches; the person or agent integrating does that.
#
#   make gate-check BRANCH=<branch> [GATES=full|quick|docs]
#
# Gates are the registry scripts/integrate/gates.tsv. Summary, one line per
# gate: $HOME/.cache/ir0-gates/integrate/<branch>/summary.txt. Never runs gates
# in the main checkout.

set -u

BRANCH=${BRANCH:-${1:-}}
GATES=${GATES:-full}
BIGMEM_MIN_MB=${IR0_BIGMEM_MIN_MB:-4096}
BIGMEM_WAIT_S=${IR0_BIGMEM_WAIT_S:-600}

die() { echo "gate-check: $*" >&2; exit 2; }

[ -n "$BRANCH" ] || die "usage: make gate-check BRANCH=<branch> [GATES=full|quick|docs]"

# Low priority for everything below (host stays usable while gates run).
if [ -z "${IR0_INTEGRATE_NICED:-}" ]; then
	export IR0_INTEGRATE_NICED=1
	exec nice -n 10 ionice -c3 "$0" "$BRANCH"
fi

COMMON=$(git rev-parse --path-format=absolute --git-common-dir 2>/dev/null) || die "not in a git repository"
MAIN=$(dirname "$COMMON")
REPO=$(cd "$(dirname "$0")/.." && pwd)

case "$BRANCH" in
master|stable|origin/*|mirror/*) die "refusing to integrate '$BRANCH'" ;;
dev) die "BRANCH must not be dev" ;;
esac
case "$GATES" in full|quick|docs) ;; *) die "GATES must be full, quick or docs" ;; esac

git rev-parse --verify -q "refs/heads/$BRANCH" >/dev/null || die "no local branch '$BRANCH'"
git rev-parse --verify -q refs/heads/dev >/dev/null || die "no local branch dev"
git merge-base --is-ancestor dev "$BRANCH" || die "'$BRANCH' is not a fast-forward of dev (rebase it on dev first)"

# Worktree of the branch (if any) and the main checkout must be clean.
BRWT=$(git worktree list --porcelain | awk -v b="refs/heads/$BRANCH" \
	'/^worktree /{w=substr($0,10)} $1=="branch" && $2==b {print w}')
for t in "$MAIN" ${BRWT:+"$BRWT"}; do
	[ -z "$(git -C "$t" status --porcelain --untracked-files=no)" ] ||
		die "uncommitted changes in $t"
done
MAIN_BRANCH=$(git -C "$MAIN" symbolic-ref -q --short HEAD || true)
[ "$MAIN_BRANCH" != "$BRANCH" ] || [ -n "$BRWT" ] || die "unexpected checkout state"
[ -z "$BRWT" ] || [ "$BRWT" != "$MAIN" ] || die "'$BRANCH' is checked out in the main checkout"

TIP=$(git rev-parse "$BRANCH")
TREE=$(git rev-parse "$BRANCH^{tree}")

if [ "$GATES" = docs ]; then
	bad=$(git diff --name-only dev "$BRANCH" |
		grep -E '\.(c|h|S|asm|mk)$|(^|/)Makefile[^/]*$' || true)
	[ -z "$bad" ] || die "GATES=docs but the diff touches code/build files: $(echo "$bad" | head -3 | tr '\n' ' ')"
fi

SAFE=$(echo "$BRANCH" | tr '/' '_')
OUT=$HOME/.cache/ir0-gates/integrate/$SAFE
SUMMARY=$OUT/summary.txt
PASSED=$OUT/passed.tsv
FAILED=$OUT/failed
mkdir -p "$OUT"
: > "$SUMMARY"
rm -f "$FAILED"
touch "$PASSED"


# This script runs inside `make gate-check`, whose -j and jobserver do not
# reach the gates' own make: they fell back to -j1 ("jobserver unavailable").
# Each gate's make starts at the top level instead, where the Makefile
# picks its -j from the cores and the RAM free at that moment
# (PARALLEL_JOBS, IR0_JOB_RAM_MB).
unset MAKEFLAGS MFLAGS MAKELEVEL
# A gate is the whole suite: a filter left in the environment never applies.
unset CONF_ONLY CONF_TIMING

LANES=$(git -C "$REPO" show "$TIP:scripts/integrate/gates.tsv" |
	awk -F'\t' '!/^#/ && NF >= 5 {print $2}' | awk '!seen[$0]++')

NPROC=$(nproc)
# The lanes share the cores.
J=$((NPROC / $(echo "$LANES" | wc -w))); [ "$J" -ge 1 ] || J=1

cleanup() {
	local lane
	for lane in $LANES; do
		git -C "$MAIN" worktree remove --force "$OUT/wt-$lane" >/dev/null 2>&1
	done
	git -C "$MAIN" worktree prune >/dev/null 2>&1
}
trap cleanup EXIT
cleanup

freeram_mb() { awk '/MemAvailable/{print int($2/1024)}' /proc/meminfo; }

wait_ram() {
	local waited=0
	while [ "$(freeram_mb)" -lt "$BIGMEM_MIN_MB" ]; do
		[ "$waited" -lt "$BIGMEM_WAIT_S" ] || return 1
		sleep 15; waited=$((waited + 15))
	done
}

# One gate of @lane in worktree @wt: its summary line, its key in passed.tsv
# when it passes, the failure file when it fails. @ht is its TMPDIR and
# HOST_TMP (QEMU disks and logs).
run_gate() {
	local lane=$1 wt=$2 ht=$3 sum=$4 name=$5 flags=$6 cmd=$7 key=$8
	local start rc=0 secs prio=()
	start=$(date +%s)
	mkdir -p "$ht"
	case ",$flags," in *,bg,*) prio=(nice -n 10) ;; esac
	# stdin is /dev/null: the registry feeds the lane's loop on stdin, and a
	# QEMU with -serial stdio would read the rest of it as guest input.
	TMPDIR=$ht "${prio[@]}" make -s -C "$wt" $cmd HOST_TMP="$ht" CONF_ONLY= \
		< /dev/null > "$OUT/g-$name.log" 2>&1 || rc=$?
	secs=$(( $(date +%s) - start ))
	echo "$name rc=$rc secs=$secs" >> "$sum"
	if [ "$rc" -ne 0 ]; then
		echo "FAIL: $lane: $name rc=$rc secs=$secs  log: $OUT/g-$name.log" > "$FAILED"
		return 1
	fi
	echo "$key" >> "$PASSED"
}

# One lane: its gates in order, in its own worktree of the tip, with its own
# TMPDIR (QEMU lock and disks) and summary. Stops at its first failure, or
# when another lane failed. A gate flagged par starts in the background and
# the lane goes on with the next gate; the lane ends when its par gates end.
# The gates flagged "last", in order, when the lanes have ended.
run_last() {
	local name lane tiers flags args key wt ht sum
	while IFS=$'\t' read -r name lane tiers flags args; do
		case "$name" in ''|'#'*) continue ;; esac
		case ",$flags," in *,last,*) ;; *) continue ;; esac
		case ",$tiers," in *",$GATES,"*) ;; *) continue ;; esac
		wt=$OUT/wt-$lane ht=$OUT/tmp-$lane sum=$OUT/summary-$lane.txt
		key="$TREE $GATES $name $args"
		if grep -qxF "$key" "$PASSED"; then
			echo "$name rc=0 secs=0 cached(same tree)" >> "$sum"
			continue
		fi
		run_gate "$lane" "$wt" "$ht" "$sum" "$name" "$flags" \
			"${args//\{J\}/$NPROC}" "$key" || return 1
	done < <(git -C "$REPO" show "$TIP:scripts/integrate/gates.tsv")
}

run_lane() {
	local lane=$1 wt=$OUT/wt-$lane ht=$OUT/tmp-$lane sum=$OUT/summary-$lane.txt
	local name lanecol tiers flags args key cmd par="" pid rc=0
	: > "$sum"
	mkdir -p "$ht"
	# One lane at a time: git reads the entries of the others, half made too.
	flock "$OUT" git -C "$MAIN" worktree add --detach "$wt" "$TIP" \
		>/dev/null 2>"$OUT/worktree-$lane.err" ||
		{ echo "$lane: cannot create $wt" > "$FAILED"; return 1; }
	while IFS=$'\t' read -r name lanecol tiers flags args; do
		case "$name" in ''|'#'*) continue ;; esac
		[ "$lanecol" = "$lane" ] || continue
		case ",$tiers," in *",$GATES,"*) ;; *) continue ;; esac
		case ",$flags," in *,last,*) continue ;; esac
		[ ! -e "$FAILED" ] || break
		key="$TREE $GATES $name $args"
		if grep -qxF "$key" "$PASSED"; then
			echo "$name rc=0 secs=0 cached(same tree)" >> "$sum"
			continue
		fi
		cmd=${args//\{J\}/$J}
		# make clean must not pull files from under a par gate.
		case ",$flags," in *,clean,*)
			for pid in $par; do
				wait "$pid" || rc=1
			done
			par=""
			[ "$rc" -eq 0 ] || break
			;;
		esac
		case ",$flags," in *,clean,*) make -s -C "$wt" clean >/dev/null 2>&1 ;; esac
		case ",$flags," in *,disk,*) rm -f "$wt/disk.img" "$ht/disk.img" ;; esac
		if [[ ",$flags," == *,bigmem,* ]] && ! wait_ram; then
			echo "$name rc=SKIP secs=0 (free RAM $(freeram_mb) MB < $BIGMEM_MIN_MB MB after ${BIGMEM_WAIT_S}s)" >> "$sum"
			echo "INCOMPLETE: $(tail -1 "$sum") (IR0_BIGMEM_MIN_MB, IR0_BIGMEM_WAIT_S)" > "$FAILED"
			rc=3
			break
		fi
		if [[ ",$flags," == *,par,* ]]; then
			run_gate "$lane" "$wt" "$ht/$name" "$sum" "$name" "$flags" "$cmd" "$key" &
			par="$par $!"
		elif ! run_gate "$lane" "$wt" "$ht" "$sum" "$name" "$flags" "$cmd" "$key"; then
			rc=1
			break
		fi
	done < "$wt/scripts/integrate/gates.tsv"
	for pid in $par; do
		wait "$pid" || [ "$rc" -ne 0 ] || rc=1
	done
	[ ! -e "$FAILED" ] || [ "$rc" -ne 0 ] || rc=1
	return "$rc"
}

start_all=$(date +%s)
pids=""
for lane in $LANES; do
	run_lane "$lane" & pids="$pids $!"
done
for pid in $pids; do
	wait "$pid"
done
[ -e "$FAILED" ] || run_last
for lane in $LANES; do
	sed "s/^/$lane: /" "$OUT/summary-$lane.txt" >> "$SUMMARY"
done
echo "wall secs=$(( $(date +%s) - start_all ))" >> "$SUMMARY"
if [ -e "$FAILED" ]; then
	cat "$FAILED"
	case $(cat "$FAILED") in INCOMPLETE*) exit 3 ;; esac
	exit 1
fi

# Report only: the merge, the pushes and any branch cleanup stay with whoever
# integrates. The script never changes dev, the remotes or the branch.
STALE=""
git merge-base --is-ancestor dev "$BRANCH" || STALE="dev moved during the gates; rebase '$BRANCH' and rerun before merging"
[ "$(git rev-parse "$BRANCH")" = "$TIP" ] || STALE="'$BRANCH' moved during the gates; rerun"
cleanup
echo "GREEN: $(grep -c " rc=" "$SUMMARY") gates on $TIP (GATES=$GATES, $(tail -1 "$SUMMARY")), summary $SUMMARY"
if [ -n "$STALE" ]; then
	echo "STALE: $STALE"
	exit 3
fi
echo "To integrate (run it yourself): ff dev to $TIP, then git push origin dev && git push mirror dev, then check both with git ls-remote."
exit 0
