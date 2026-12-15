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
TSV=$REPO/scripts/integrate/gates.tsv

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
HT=$OUT/tmp
WT=$OUT/wt
SUMMARY=$OUT/summary.txt
PASSED=$OUT/passed.tsv
mkdir -p "$OUT" "$HT"
: > "$SUMMARY"
touch "$PASSED"

NPROC=$(nproc)
J=$((NPROC - 1)); [ "$J" -ge 1 ] || J=1

# This script runs inside `make gate-check`, whose -j and jobserver do not
# reach the gates' own make: they fell back to -j1 ("jobserver unavailable").
# Each gate gets its own -j instead, from the cores and the RAM free right
# now: one job per core, at most one per IR0_JOB_RAM_MB of free RAM, so a
# busy desktop gets fewer.
unset MAKEFLAGS MFLAGS MAKELEVEL
JOB_RAM_MB=${IR0_JOB_RAM_MB:-400}
build_jobs() {
	local by_ram=$(( $(freeram_mb) / JOB_RAM_MB ))
	local j=$NPROC
	[ "$by_ram" -lt "$j" ] && j=$by_ram
	[ "$j" -ge 1 ] || j=1
	echo "$j"
}

QLOCK=${TMPDIR:-/tmp}/ir0-qemu.lock
# Recipes that take the lock themselves are not wrapped a second time.
if git -C "$REPO" grep -q 'ir0-qemu\.lock' "$TIP" -- Makefile ':!scripts/integrate.sh' '*.mk' '*.sh'; then
	OUTER_LOCK=0
else
	OUTER_LOCK=1
fi

cleanup() {
	git -C "$MAIN" worktree remove --force "$WT" >/dev/null 2>&1
	git -C "$MAIN" worktree prune >/dev/null 2>&1
}
trap cleanup EXIT
cleanup
git -C "$MAIN" worktree add --detach "$WT" "$TIP" >/dev/null 2>&1 || die "cannot create $WT"

freeram_mb() { awk '/MemAvailable/{print int($2/1024)}' /proc/meminfo; }

wait_ram() {
	local waited=0
	while [ "$(freeram_mb)" -lt "$BIGMEM_MIN_MB" ]; do
		[ "$waited" -lt "$BIGMEM_WAIT_S" ] || return 1
		sleep 15; waited=$((waited + 15))
	done
}

CUR_ISA=
fail_line=
n_ran=0
while IFS=$'\t' read -r name isa tiers flags args; do
	case "$name" in ''|'#'*) continue ;; esac
	case ",$tiers," in *",$GATES,"*) ;; *) continue ;; esac
	key="$TREE $GATES $name $args"
	if grep -qxF "$key" "$PASSED"; then
		echo "$name rc=0 secs=0 cached(same tree)" >> "$SUMMARY"
		CUR_ISA=$isa
		continue
	fi
	cmd=${args//\{J\}/$J}
	start=$(date +%s)
	rc=0
	(
		cd "$WT" || exit 99
		# make clean only when the ISA changes or the gate asks for it
		case ",$flags," in
		*,clean,*) [ -z "$CUR_ISA" ] || make -s clean >/dev/null 2>&1 ;;
		*) [ -z "$CUR_ISA" ] || [ "$CUR_ISA" = "$isa" ] || make -s clean >/dev/null 2>&1 ;;
		esac
		case ",$flags," in *,disk,*) rm -f "$WT/disk.img" "$HT/disk.img" ;; esac
		exit 0
	) < /dev/null
	if [[ ",$flags," == *,bigmem,* ]] && ! wait_ram; then
		echo "$name rc=SKIP secs=0 (free RAM $(freeram_mb) MB < $BIGMEM_MIN_MB MB after ${BIGMEM_WAIT_S}s)" >> "$SUMMARY"
		fail_line=$(tail -1 "$SUMMARY")
		echo "INCOMPLETE: $fail_line"
		echo "gate-check: not enough free RAM for $name; retry when the host is idle (IR0_BIGMEM_MIN_MB, IR0_BIGMEM_WAIT_S)" >&2
		exit 3
	fi
	run=(make -s -j"$(build_jobs)" -C "$WT" $cmd HOST_TMP="$HT")
	# stdin is /dev/null: the registry feeds this loop on stdin, and a
	# QEMU with -serial stdio would read the rest of it as guest input.
	if [[ ",$flags," == *,qemu,* ]] && [ "$OUTER_LOCK" = 1 ]; then
		flock "$QLOCK" "${run[@]}" < /dev/null > "$OUT/g-$name.log" 2>&1 || rc=$?
	else
		"${run[@]}" < /dev/null > "$OUT/g-$name.log" 2>&1 || rc=$?
	fi
	CUR_ISA=$isa
	secs=$(( $(date +%s) - start ))
	echo "$name rc=$rc secs=$secs" >> "$SUMMARY"
	n_ran=$((n_ran + 1))
	if [ "$rc" -ne 0 ]; then
		echo "FAIL: $(tail -1 "$SUMMARY")  log: $OUT/g-$name.log"
		exit 1
	fi
	echo "$key" >> "$PASSED"
done < "$TSV"

# Report only: the merge, the pushes and any branch cleanup stay with whoever
# integrates. The script never changes dev, the remotes or the branch.
STALE=""
git merge-base --is-ancestor dev "$BRANCH" || STALE="dev moved during the gates; rebase '$BRANCH' and rerun before merging"
[ "$(git rev-parse "$BRANCH")" = "$TIP" ] || STALE="'$BRANCH' moved during the gates; rerun"
cleanup
echo "GREEN: $(wc -l < "$SUMMARY") gates on $TIP (GATES=$GATES), summary $SUMMARY"
if [ -n "$STALE" ]; then
	echo "STALE: $STALE"
	exit 3
fi
echo "To integrate (run it yourself): ff dev to $TIP, then git push origin dev && git push mirror dev, then check both with git ls-remote."
exit 0
