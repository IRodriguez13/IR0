# KTM — Kernel Test / Trace Module (agent index)

> **Last verified:** 2026-09-22  
> **Full guide:** [`../KTM.md`](../KTM.md) (internals + **klog layers** + kernel/user API)  
> **Source of truth:** `includes/ir0/ktm/*`, `ktm/` (incl. `klog.c`), `tests/ktm/`, `make ktm-run`,  
> `make ktm-userdev-*`, [`../HARNESS_MAP.md`](../HARNESS_MAP.md),
> [`KTM_FASE_PARITY.md`](../KTM_FASE_PARITY.md) (historical)

KTM is IR0's **sole kernel-side test and diagnostic source of truth**: typed events,
checkpoints, snapshots/probes, scenarios, `/dev/ktm` control plane, and host runners.
Human serial logging is **klog** (`<ir0/ktm/klog.h>`), not raw `serial_print`.
Legacy kernel `[FASE` serial is **retired** (arch-guard enforced).

**Agent policy:** prefer KTM scenarios / `libktm-user` / `KTM_CHECKPOINT` / `klog_*`
over new ad-hoc serial dialects. See [`HARNESS_MAP.md`](../HARNESS_MAP.md)
before claiming a wave-era case is covered. For how to author scenarios or
userdev pilots, read **[`KTM.md`](../KTM.md)** first.

The adoption ratchet (`make ktm-adoption-guard`, run by `test-fast`) keeps new
`setup/pid1/*_{smoke,probe,stress}.c` harnesses from being added as serial-only
tests. Legacy files are listed in `tests/tools/ktm_legacy_baseline.txt`; converting
one to KTM means deleting its line. The in-kernel `tests/ktest/test_*.c` suite
reports through the `kernel.ktest` KTM scenario (`ktest_bridge.c`), and the
guard verifies that bridge plus the `kernel-tests` PASS gate. The guard also
checks that every `tests/ktm/userdev` pilot includes `libktm_user.h` and every
`tests/ktm/scenarios` file registers a scenario.

---

## Facade

| Layer | Path |
|-------|------|
| Public API (kernel) | `#include <ir0/ktm/ktm.h>` or `#include <ktm.h>` via `includes/ir0/ktm.h` |
| Human log | `#include <ir0/ktm/klog.h>` — `[ts] [LEVEL] [COMP]` |
| Private KTM helpers | `#include <ktm_internal.h>` (`ktm/include/`; **no** `../` / quoted paths) |
| Userspace UAPI | `#include <ir0/ktm/uapi.h>` + `/dev/ktm` (`tests/ktm/lib/`) |
| Implementation | `ktm/*.c` (internals; no scenarios) |
| In-kernel scenarios | `tests/ktm/scenarios/` |
| Host tooling | `tests/tools/ktm_runner.py`, `tests/tools/ktm_userdev_runner.py`, `tests/tools/smoke_autokill.py` |
| Userspace pilot | `tests/ktm/userdev/` (`ktm_fork_wait_case`, `ktm_cow_touch_case`, …) |
| Runit smoke tags | `setup/runit/ir0_smoke_tag.h` |

arch-guard rule `[ktm-include]` forbids relative/quoted includes into KTM from `ktm/` and `includes/ir0/ktm*`.
Makefile puts `-Iktm/include` **before** `-Iincludes/ir0` so `<ktm.h>` is not shadowed by the thin facade `includes/ir0/ktm.h`.

---

## Tiers (Kconfig)

| Tier | Kconfig | Role |
|------|---------|------|
| Core | `CONFIG_KTM` | checkpoints, panic class |
| Events | `CONFIG_KTM_EVENTS` | typed ring + transport `KTM\|…` |
| Flight | `CONFIG_KTM_FLIGHT` | panic dump of ring |
| Test | `CONFIG_KTM_TEST` | boot scenarios |
| Userdev | `CONFIG_KTM_USERDEV` | `/dev/ktm` |
| Fault | `CONFIG_KTM_FAULT` | stub (off in prod) |

---

## Gates

```bash
make -s kernel-tests                 # in-kernel battery + KTM boot suite (lifecycle, pipe, cow_fork, exec, …)
make -s ktm-userdev-cow-run          # cow_touch via /dev/ktm (fork COW page, MAP_FIXED split)
make -s ktm-userdev-fork-storm-run   # real fork/exit/wait depth, no process or frame leak
make -s smoke-mm-cow-lazy            # lazy brk + lazy mmap + fork COW A-D
make -s arch-guard                   # forbids [FASE in kernel trees
```

The rest of the old `ktm-run` / `ktm-userdev-*` / `smoke-*` catalog was
removed in 2480a5dd. The cases under `tests/ktm/userdev/` still run by hand
through `tests/tools/ktm_userdev_runner.py`; a case gets a goal in
`scripts/make/ktm-userdev.mk` once it passes on the current tree.

**Virtio for testing:** QEMU `-virtfs` / virtio-9p mounts a host directory at guest `/mnt/host`.
KTM cases may write result files there (`ktm_fork_storm.txt`, `ktm_exec_drain.txt`,
`ktm_reap_drain.txt`); the host runner checks the file without scraping serial alone.
Not virtiofs/FUSE.
**`mm.cow_fork` scenario:** process/frame bookkeeping after fork (bounded frame growth).
Deep COW data-plane remains `make smoke-mm-cow-lazy` — see
[`mandocs/en/mm.md`](../mandocs/en/mm.md).

Names and aliases: **[`HARNESS_MAP.md`](../HARNESS_MAP.md)**.
Historical wave → KTM map: **[`KTM_FASE_PARITY.md`](../KTM_FASE_PARITY.md)**.

---

## Legacy notes (flight recorder)

Older flight macros remain in `ktm/include/ktm.h` (`KTM_FLIGHT`, …). New code should
use `ktm_event_emit4` / `KTM_CHECKPOINT` / scenarios.
