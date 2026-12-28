# IR0 Kernel Manager (kmang)

| Field | Value |
|-------|-------|
| Status | Standalone host tool; not a root Makefile target |
| Source | `scripts/kernel_manager.py` |
| Tests | `tests/host/test_kernel_manager.py` |
| Scope | Persistent-machine kernel ISO catalog |

`kernel_manager.py` is retained for persistent-machine experiments and for
operators that already have a catalog under `IR0-machines/`. The current
kernel-only Makefile deliberately does **not** provide `make kmang`, `make
poweron`, or `make kernel-manager-*`. Use `make run` with an explicit `DISK=…`
for the supported runtime flow.

## CLI

Every invocation needs a machine directory. The command is deterministic and
does not require a terminal:

```sh
python3 scripts/kernel_manager.py --machine-dir IR0-machines/x86_64/desktop/default \
  --arch x86_64 list
python3 scripts/kernel_manager.py --machine-dir … --arch x86_64 \
  --source kernel-x64-userspace.iso --version 0.0.1-rc5 compare
python3 scripts/kernel_manager.py --machine-dir … --arch x86_64 \
  info 0.0.1-rc5-build123 --json
python3 scripts/kernel_manager.py --machine-dir … --arch x86_64 help
```

The subcommands are `install`, `install-workspace`, `select`, `delete`,
`prune`, `list`, `info`, `verify`, `resolve`, `workspace`, `compare`, `help`,
and `tui`. `compare` returns status 1 when the workspace image differs from
Default; this is an expected drift result, not a tool failure. Invalid input
and catalog failures return status 2.

## TUI contract

Run the same command with the `tui` subcommand from an interactive terminal.
The bottom legend and `h`, `?`, or F1 always expose the complete binding set:

| Key | Action |
|-----|--------|
| ↑/↓, PgUp/PgDn | Move or page the selection |
| `i` | Enroll the workspace ISO and select it as Default |
| `r` | Rebuild the workspace ISO, then enroll it |
| Enter | Select the highlighted catalog entry |
| `b` | Verify Default/Fallback and leave with the boot result |
| `c` | Compare workspace bytes and identity with Default |
| `s` | Show metadata and provenance |
| `v` | Verify and enroll metadata |
| `d` | Delete the highlighted non-Default/non-Fallback entry (twice) |
| `p` | Prune all entries except Default and Fallback (twice) |
| `h`, `?`, F1 | Scrollable help overlay |
| `q`, Esc | Quit without selecting or booting |

The TUI never silently substitutes a different image. `Default` is the
`kernel-current.iso` symlink and `Fallback` is the previous Default after a
selection. `resolve` verifies Default first and then Fallback; if both are
present but invalid it fails instead of booting an unverified workspace image.

## Catalog identity and safety

An entry is named `{IR0_VERSION_STRING}-build{N}`. `N` comes from the embedded
`ir0_build_number` ELF symbol and is local to the builder's `.build_number`; it
is not a global release identifier. Enrollment checks, in order:

1. the ISO contains an extractable supported kernel payload;
2. ELF machine type matches `--arch` when supplied;
3. embedded build and release match the catalog id;
4. SHA-256 and metadata agree with the immutable catalog copy.

The store rejects path traversal, build/id mismatches, architecture mismatches,
and same-id images with different bytes. A per-machine `flock` prevents two
writers from mutating the catalog concurrently. Metadata records the digest,
embedded identity, optional provenance, and source-tree commit.

## Relationship to the active build

`make run` does not consult this catalog. The active Makefile builds and runs
the workspace artifact selected by `ARCH`/`BOARD`; ISD userspace is supplied by
the sibling ISD project and attached with `DISK=…`. Do not document kmang as a
replacement for ISD package management or for KTM in-guest tests.

## Verification

```sh
python3 tests/host/test_kernel_manager.py
make test-fast
make arch-guard
```

The host tests create temporary catalogs and synthetic ELF/ISO payloads; they
do not mutate `IR0-machines/`. If `mandoc` is installed, regenerate the local
manual with `make mandocs-en` and inspect `IR0-kmang(7)`.
