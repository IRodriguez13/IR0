#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Integrate a branch into dev: gate battery on the branch tip, fast-forward
# dev, push origin then mirror, verify both, drop the branch.
#
#   make integrate BRANCH=<branch> [GATES=full|quick|docs] [DRY_RUN=1]
#
# Gates are the registry scripts/integrate/gates.tsv. Summary, one line per
# gate: $HOME/.cache/ir0-gates/integrate/<branch>/summary.txt. Never touches
# master, never runs gates in the main checkout, never retries a push.

set -u

BRANCH=${BRANCH:-${1:-}}
GATES=${GATES:-full}
DRY_RUN=${DRY_RUN:-0}
BIGMEM_MIN_MB=${IR0_BIGMEM_MIN_MB:-4096}
BIGMEM_WAIT_S=${IR0_BIGMEM_WAIT_S:-600}

die() { echo "integrate: $*" >&2; exit 2; }

[ -n "$BRANCH" ] || die "usage: make integrate BRANCH=<branch> [GATES=full|quick|docs] [DRY_RUN=1]"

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
	)
	if [[ ",$flags," == *,bigmem,* ]] && ! wait_ram; then
		echo "$name rc=SKIP secs=0 (free RAM $(freeram_mb) MB < $BIGMEM_MIN_MB MB after ${BIGMEM_WAIT_S}s)" >> "$SUMMARY"
		fail_line=$(tail -1 "$SUMMARY")
		echo "INCOMPLETE: $fail_line"
		echo "integrate: not enough free RAM for $name; retry when the host is idle (IR0_BIGMEM_MIN_MB, IR0_BIGMEM_WAIT_S)" >&2
		exit 3
	fi
	run=(make -s -C "$WT" $cmd HOST_TMP="$HT")
	if [[ ",$flags," == *,qemu,* ]] && [ "$OUTER_LOCK" = 1 ]; then
		flock "$QLOCK" "${run[@]}" > "$OUT/g-$name.log" 2>&1 || rc=$?
	else
		"${run[@]}" > "$OUT/g-$name.log" 2>&1 || rc=$?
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

# Another integration may have moved dev while the gates ran.
git merge-base --is-ancestor dev "$BRANCH" || die "dev moved during the gates; rebase '$BRANCH' and rerun"
[ "$(git rev-parse "$BRANCH")" = "$TIP" ] || die "'$BRANCH' moved during the gates; rerun"
echo "GREEN: $(wc -l < "$SUMMARY") gates on $TIP (GATES=$GATES), summary $SUMMARY"

step() {
	if [ "$DRY_RUN" = 1 ]; then echo "DRY_RUN: $*"; return 0; fi
	"$@"
}
stop() { echo "integrate: '$*' failed; stopping, nothing retried. Inspect before continuing." >&2; exit 4; }

if [ "$MAIN_BRANCH" = dev ]; then
	step git -C "$MAIN" merge --ff-only "$BRANCH" || stop merge
else
	step git -C "$MAIN" push . "$BRANCH:dev" || stop push-local
fi
step git -C "$MAIN" push origin dev || stop "push origin dev"
step git -C "$MAIN" push mirror dev || stop "push mirror dev"

if [ "$DRY_RUN" = 1 ]; then
	echo "DRY_RUN: git ls-remote origin refs/heads/dev; git ls-remote mirror refs/heads/dev (expect $TIP)"
else
	for r in origin mirror; do
		got=$(git -C "$MAIN" ls-remote "$r" refs/heads/dev | cut -f1)
		[ "$got" = "$TIP" ] || { echo "integrate: $r dev is $got, expected $TIP" >&2; exit 4; }
	done
fi
cleanup
[ -z "$BRWT" ] || step git -C "$MAIN" worktree remove "$BRWT" || stop "worktree remove"
step git -C "$MAIN" branch -d "$BRANCH" || stop "branch -d"
echo "INTEGRATED: $BRANCH at $TIP on dev, origin and mirror$([ "$DRY_RUN" = 1 ] && echo " (DRY_RUN)")"
exit 0
