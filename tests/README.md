# IR0 tests

Everything that tests IR0 is in this directory. A test goes by what it needs
to run, not by the subsystem it covers.

| Directory | What is in it | Runs with |
|---|---|---|
| `host/` | Kernel and Rust code built as programs of this machine, and the tests of our own scripts | `make test-fast` |
| `kernel_memsafe/` | The same, under Valgrind | `make kernel-memsafe` |
| `ktest/` | Tests linked into the kernel, at boot | `make kernel-tests` |
| `ktm/` | Scenarios of the kernel test module, in the kernel and from userspace | at every boot, `make kernel-tests` |
| `conformance/` | The Linux system calls: one program, over 800 cases, x86_64, arm64 and hosted | `make ir0-conformance` |
| `selftests/` | One small program per boot, for what cannot share one | `make ir0-selftest-<name>` |
| `ltp/` | The runner of the Linux Test Project cases | `tools/ltp_harness.py` |
| `wasm/` | The WebAssembly build | `make wasm-conformance` |
| `smoke/` | Whole systems in QEMU: boot, log in, type, plug a USB keyboard | `make smoke-…`, or by hand |
| `tools/` | What starts QEMU, reads its log and gives the verdict | the targets above |

The rules of `make` are in `scripts/make/`. The kernel's side of KTM is `ktm/`
at the root: it is part of the kernel.

## Which one do I write?

- **A system call or something a program sees:** a case in `conformance/`.
  It also has to pass on Linux.
- **A function with no hardware behind it:** a test in `host/`; it runs in
  milliseconds.
- **Something only the kernel can look at**, such as a leaked frame: `ktest/`.
- **A device, a login, a desktop:** a script in `smoke/`.

A bug fix comes with a test that fails without it.

## Before a pull request

`make ctr` has to end in `CTR_OK`. The maintainer runs the long ones with
`make gate-check BRANCH=<branch> GATES=full`.
