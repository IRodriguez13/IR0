<p align="center">
  <img src="scripts/kconfig/assets/ir0logo.png" alt="IR0 logo" width="144" />
</p>

# IR0 Kernel

Unix-like hobby kernel with a portable core, x86-64 as the primary runtime, and
an ARM64 bring-up path under QEMU. IR0 exposes a deliberately small Linux-shaped
ABI; userspace is built separately by [ISD](https://github.com/IRodriguez13/ISD).

The repository currently tracks the `v0.0.1` release line. ARM64 Raspberry Pi
3/4/5 builds are compile/link targets; the supported virtual runtime is QEMU
`virt`. SMP and desktop-class userspace remain future work.

**[Try it in your browser](https://irodriguez13.github.io/IR0-web/)**: IR0
compiled to WebAssembly, with a shell.

## What runs on it

Debian's own packages, unmodified, on the IR0 kernel in QEMU:

| | |
|---|---|
| ![Minecraft on the MATE desktop](scrshots/debian-mate-minecraft.png) | ![LibreOffice Writer on the Xfce desktop](scrshots/debian-xfce-libreoffice.png) |
| Minecraft on a multiplayer server, in MATE | LibreOffice Writer, in Xfce |
| ![Firefox downloading a file on the Xfce desktop](scrshots/debian-xfce-firefox.png) | ![MATE's system monitor next to Minecraft](scrshots/debian-mate-monitor.png) |
| Firefox, downloading at 4.9 MB/s | Four CPUs and 4 GiB of memory, while Minecraft runs |

Want to help? Start with [CONTRIBUTING.md](CONTRIBUTING.md) and the
[good first issues](https://github.com/IRodriguez13/IR0/labels/good%20first%20issue).

## IR0 and ISD

| Repository | Owns |
|---|---|
| **IR0** | kernel, drivers, UAPI, boot images, tests and architecture facades |
| **ISD** | libc, BusyBox, init/services, packages, rootfs and disk images |

IR0 never silently builds or patches ISD. `make run` boots an existing artifact;
attach an ISD disk explicitly with `DISK=…`. Without `/sbin/init` on that disk,
the kernel stops at the init handoff.

## Quick start

```bash
git clone https://github.com/IRodriguez13/IR0.git
cd IR0
make check-env
make defconfig
make ir0
make run
```

ARM64 QEMU:

```bash
make ir0 arm64
make run arm64
```

To boot an ISD image:

```bash
make run DISK=../ISD/out/x86_64/images/minimal/disk.img
```

See [SETUP.md](SETUP.md) for host dependencies and [Documentation/README.md](Documentation/README.md)
for the subsystem map.

## Common commands

| Command | Purpose |
|---|---|
| `make ir0 [arm64] [up]` | Build the kernel artifact: SMP, or UP with `up` |
| `make run [arm64]` | Boot an existing artifact in QEMU (4 CPUs for an SMP kernel; `QEMU_SMP=N`) |
| `make ir0 hosted` | Build IR0 as a program of this machine; `make run` then runs it |
| `make menuconfig` | Configure the kernel |
| `make test-fast` | Fast host/architecture validation |
| `make ctr` | Merge gate: build matrix plus 98 host contracts |
| `make kernel-tests` | In-kernel QEMU test battery |
| `make arch-guard` | Enforce ISA boundary rules |
| `make clean` | Remove generated build output |
| `make help` | Show the complete public target list |

Documentation and man pages:

```bash
make mandocs-en
make mandocs-es
man ir0 vfs
```

## Evidence

Runtime screenshots are kept in [`scrshots/`](scrshots/README.md), separate
from build-tool assets under `scripts/kconfig/assets/`.

## Scope and failure model

The x86-64 path includes process management, demand paging/COW paths, VFS,
TTY/console, pseudo-filesystems, networking contracts and userspace bring-up.
ARM64 shares the generic core but does not yet claim x86 feature parity.

Kernel assertions and classified faults enter `panicex()`; userspace faults are
reported without continuing through corrupted kernel state. See
[`Documentation/HARDENING.md`](Documentation/HARDENING.md) and
[`Documentation/USERSPACE.md`](Documentation/USERSPACE.md).

## License

GNU General Public License v3.0 — see [LICENSE](LICENSE). Third-party trees keep
their own licenses under `setup/`.
