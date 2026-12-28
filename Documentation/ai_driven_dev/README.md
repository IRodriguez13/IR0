# AI-Assisted Development for IR0

This directory is the **tracked, versioned** copy of rules and skills for AI coding
agents (Cursor, Claude Code, Copilot Workspace, etc.) working on the IR0 kernel.

Local IDE configuration under `.cursor/` is **gitignored** and must be installed from
here when setting up a developer machine (`make ai-dev-rules-install`). Do **not**
commit rules under `.cursor/rules/` in the repository root.

Retired early rootfs (Q1): [`early-rootfs-retirement.md`](early-rootfs-retirement.md).

## Why this exists

- Share agent constraints with contributors who do not use Cursor.
- Keep architecture rigor, commit hygiene, and tier roadmap in the repository.
- Avoid coupling project policy to a single vendor IDE layout.

## Layout

| Path | Purpose |
|------|---------|
| `AGENTS.md` | Short agent entrypoint (style, endpoints, tier map) |
| `rules/*.md` | Full rule set (architecture, tiers, git hygiene, multi-agent) |
| `rules-digest.md` | Compact digest of every rule; read first (guarded by `make arch-guard`) |
| `skills/ctr/SKILL.md` | CTR checklist — compile gates and facade discipline |
| `skills/baseline-compare/SKILL.md` | Unpatched vs patched runs (`scripts/baseline_compare.sh`) and internal branch cleanup |
| `smp-entry-gate.md` | When SMP work may start: four criteria checked by `make smp-entry-gate` |
| `smp-scheduler-design.md` | SMP scheduler design: rq lock handover, per-CPU current, task lifetime, lock order, staged plan |
| `hosted-design.md` | IR0 as a Linux process (UML, rump): shape, stages H0-H5, KTM over a socket |
| `pseudo-fs-migration.md` | Decision Q3: proc/devfs/sysfs/heartfs as `file_system_type` mounts — current routing, needed ops, ordered steps |
| `console-layers.md` | tty / console / video driver split: call graph, interfaces, migration steps |

## Install into Cursor (local only)

From the repository root:

```bash
make ai-dev-rules-install
# or
python3 scripts/sync_ai_dev_rules.py install
```

This copies rules into `.cursor/rules/*.mdc`, every tracked skill into `.cursor/skills/<name>/`,
and `AGENTS.md` to the repository root (also gitignored).

## Export after editing local Cursor rules

If you maintain rules in `.cursor/` first:

```bash
python3 scripts/sync_ai_dev_rules.py export
```

Review the diff under `Documentation/ai_driven_dev/` before committing.

## Rule index

| Rule | Scope | Summary |
|------|-------|---------|
| `kernel-architecture-rigor.md` | always | Facades, SPDX, testing, honest docs |
| `ir0-bugfix-red-green-proof.md` | always | Reproduce on the unpatched tree, prove the same test passes with the fix |
| `ir0-baseline-branches.md` | always | Compare against the unpatched kernel in throwaway trees; delete internal branches after merge and push |
| `kernel-c-allman-style.md` | C sources | Allman brace style |
| `kernel-docs-language-policy.md` | `**/*.md` | English primary; Spanish in `Documentation/esp/` |
| `ir0-git-commit-hygiene.md` | always | Maintainer author only; Signed-off-by; never Co-authored-by |
| `ir0-roadmap-research-multiagent.md` | always | T0–T3 tiers, web research, CTR gates |
| `ir0-development-plan-mode.md` | always | When to plan before coding |
| `ir0-development-multiagent-format.md` | always | Parallel agents and oleada report format |
| `ir0-userspace-monolith-debt.md` | always | Syscall split targets, facade copies |
| `ir0-smoke-autokill.md` | always | QEMU smokes via `tests/tools/smoke_qemu_run.sh` / `smoke_autokill.py` |
| `ir0-version-stamp.mdc` | always | Lockstep `version.h` / Makefile with upstream tags |
| `ir0-no-userspace-patches.md` | always | Kernel-first ABI; no BusyBox/musl belts |
| `ir0-userspace-first-linux-abi.md` | always | Linux ground truth before userspace patches |
| `ir0-api-public-private.md` | always | Facade naming; anti cross-coupling |
| `ir0-scale-within-patterns.md` | always | Keep growing, but new code enters with the common-core patterns and their guards |
| `ir0-source-layout.md` | always | Subsystems hold only generic code in per-responsibility subdirectories; ISA code (asm, atomics, barriers, MMU) lives in `arch/` behind Linux-named facades |
| `ir0-smoke-behavior-validation.md` | always | QEMU smoke guards and multi-trial |
| `ir0-ktm-instrumentation.md` | on demand | KTM tags and panic metadata |
| `ir0-ktm-first-validation.md` | always | Prefer KTM guest checks; area goals for COW/fork/MM |
| `ir0-ci-local-pre-push.md` | always | Pre-push order: `test-fast`, `kernel-tests`, `ctr` |
| `ir0-ktm-host-portability-safety.md` | always | KTM host tooling is UNIX-portable and never risks host RAM/disk |
| `ir0-linux-fork-debug-reference.md` | on demand | `$LINUX_TREE` fork debug workflow |
| `ir0-workspace.md` | always | Tier map and CTR gates (installed locally) |
| `ir0-arm64-rpi5-x86-regression-gate.md` | always | ARM64/RPi5 work must preserve facades and keep x86_64 green |
| `oss-kernel-reference.md` | on demand | Cross-check MM/exec/syscall invariants |
| `../includes/ir0/smp_convergence.h` | on demand | Linux path map for SMP/net/locking (comments; pair with `oss-kernel-reference`) |
| `ir0-tier-t0-os-functional.md` | tier T0 | OS + ktest/contracts scope |
| `ir0-tier-t1-userspace-posix.md` | tier T1 | init + musl + syscalls |
| `ir0-tier-t2-graphics-fullscreen.md` | tier T2 | fb0, input, mmap clients |
| `ir0-tier-t3-desktop-minimal.md` | tier T3 | WM/desktop (planning only) |

## Mandatory agent workflow (CTR)

Every kernel bug fix needs red/green proof first: run the new test on the
unpatched tree (must fail), then on the patched tree (must pass), and once more
with the fix reverted. See `rules/ir0-bugfix-red-green-proof.md`.

After substantial kernel changes, agents must run:

```bash
make -s kernel-x64.bin
make -s arch-guard
make -s build-matrix-min
make -s -C tests/host run
```

See `skills/ctr/SKILL.md` for the full checklist.

## Other AI tools

- **Generic agents:** point the system prompt at `AGENTS.md` plus relevant `rules/*.md`.
- **CI / review bots:** enforce `ir0-git-commit-hygiene.md` and `kernel-architecture-rigor.md`.
- **Human docs:** subsystem behavior lives in `Documentation/*.md`; this tree is policy only.
