# Virtio in IR0 (QEMU)

> **Last verified:** 2026-09-02  
> **Build note (2026-10-29):** the `smoke-*` targets quoted below were removed
> with the legacy QA catalog. Build the kernel with `make ir0`, attach disks with
> `make run DISK=…`, and pass extra QEMU flags through `IR0_QEMU_EXTRA`.
> **Source of truth:** `drivers/virtio/net.rs`, `fs/9p/hostshare_9p.c`,  
> `scripts/run_qemu.sh`, [`HOSTSHARE_PRODUCT.md`](HOSTSHARE_PRODUCT.md)

virtio-blk, virtio-9p, virtio-gpu, virtio-net and virtio-console run on the virtio 1.x core in Rust
(`rust/kernel/virtio`, `drivers/virtio/*.rs`): modern devices only
(`disable-legacy=on` on PCI, `virtio-mmio.force-legacy=false` on arm64),
interrupt driven (MSI-X on PCI, or the shared INTx line for a device
without it, as `-nic user,model=virtio-net-pci` makes; the GIC line on virtio-mmio).
Two product paths matter for day-to-day use:

| Device | Guest view | What it is for |
|--------|------------|----------------|
| **virtio-9p-pci** | `mount -t 9p ir0share /mnt/host` | Host directory ↔ guest files (drop ELF, edit, chaos R/W) |
| **virtio-net** (`-pci` / `-device`) | `eth<n>` | The NIC on arm64 `virt`; on x86-64 the alternate to RTL8139 and e1000 |

**Not** in scope yet: virtiofs/FUSE, VirtualBox shares.

Spanish summary: [`esp/virtio.md`](esp/virtio.md).

## virtio-9p (hostshare)

### QEMU flags (canonical)

```bash
SHARE=/tmp/ir0-share   # host directory
mkdir -p "$SHARE"
echo from_host > "$SHARE/host_marker.txt"

qemu-system-x86_64 \
  -cdrom kernel-x64.iso \
  -drive file=disk.img,format=raw,if=ide,index=0 \
  -fsdev local,id=ir0fs,path=$SHARE,security_model=none \
  -device virtio-9p-pci,fsdev=ir0fs,mount_tag=ir0share,disable-legacy=on \
  -serial stdio -m 256M
```

`mount_tag=ir0share` must match the guest mount source name.

### Inside the guest

```sh
mkdir -p /mnt/host
mount -t 9p ir0share /mnt/host
ls /mnt/host
cat /mnt/host/host_marker.txt
echo guest_ok >/mnt/host/from_guest.txt
umount /mnt/host
# Host should now see $SHARE/from_guest.txt
```

BusyBox may need `busybox mount -t 9p …` if `mount` is not the applet you expect.

### Automated checks

The old `smoke-hostshare-*` / `smoke-session-chaos` targets no longer exist.
Drive the same sequence manually from a shell in the guest (the commands above)
or script it against a known ISD-built disk.

Product “drop a binary” recipe: [`HOSTSHARE_PRODUCT.md`](HOSTSHARE_PRODUCT.md).

### Manual interactive (GTK)

```bash
make -s ir0                        # rebuild kernel-x64.iso after kernel changes
# Ensure disk has accounts (ISD rootfs or seed). Then:
make run DISK=$IR0_ISD_DISK
```

To use the `ir0share` tag instead of the automatic `dennis` share:

```bash
IR0_DENNIS_9P=0 IR0_QEMU_EXTRA="\
  -fsdev local,id=ir0fs,path=$SHARE,security_model=none \
  -device virtio-9p-pci,fsdev=ir0fs,mount_tag=ir0share,disable-legacy=on" \
  make run DISK=$IR0_ISD_DISK
```

Mount `/mnt/host` after login; edit on the host, re-read in the guest (or reverse).

## virtio-net

`drivers/virtio/net.rs` drives modern virtio-net (virtio 1.x) on PCI and on
virtio-mmio: receive buffers wait on queue 0, frames go out on queue 1 with a
zeroed `virtio_net_hdr_v1` (no offloads), and the queue interrupt hands frames
to the stack. Each card registers as the next free **`eth<n>`** (Linux
naming), with the MAC address the device reports.

```bash
# Manual check: boot without rtl8139 (IR0_NET disables the default NIC).
IR0_NET=0 IR0_QEMU_EXTRA="-device virtio-net-pci,netdev=n0 \
  -netdev user,id=n0" make run console
```

Manual QEMU sketch (user networking):

```bash
qemu-system-x86_64 ... \
  -netdev user,id=n0 \
  -device virtio-net-pci,netdev=n0
```

Then in guest: `ifconfig`, `route`, `ping -c 3 10.0.2.2` (user-net gateway).
Default product images often use RTL8139; virtio-net is the alternate NIC path.

## virtio-gpu display size

The host's display is the preferred mode of `Virtual-1`; the standard VESA
sizes follow it, since IR0 does not read the EDID. When the host changes the
display (`VIRTIO_GPU_EVENT_DISPLAY`), the `virtio_gpu` thread asks for its size
again and sends the `change` uevent of `card0` with `HOTPLUG=1`, as Linux does.
What to do with it is the desktop's: Xorg lists the new mode, and `xrandr
--output Virtual-1 --auto` or a settings daemon takes it. The text console keeps
its size.

QEMU's display says how large that is:

| Display | Size the guest is told |
|---------|------------------------|
| `-display none`, VNC, SDL | `xres`x`yres` of the device (1280x800) until the viewer resizes |
| `-display gtk` | its window, 640x480 when it opens; a Linux guest gets the same |

`make run` opens an SDL window for that reason (`IR0_DISPLAY=gtk` for the other).

Tests: `drm_display_hotplug` (conformance), `make smoke-x86-boot-screen`.

## virtio-console ports (host channels, clipboard)

`drivers/virtio/console.rs` drives virtio-serial devices with
`VIRTIO_CONSOLE_F_MULTIPORT`. Port M of device N is `/dev/vportNpM`; its name is
`/sys/class/virtio-ports/vportNpM/name`, from which udev makes
`/dev/virtio-ports/<name>` (the kernel does not). One open at a time; with the
host end closed `read` returns 0, `poll` says `POLLHUP` and a write waits, as on
Linux. There is no `hvc` terminal: `virtconsole` ports cannot be opened.

A port wired to a host socket, and the clipboard agent's port:

```bash
qemu-system-x86_64 ... \
  -device virtio-serial-pci \
  -chardev socket,id=c0,path=/tmp/port.sock,server=on,wait=off \
  -device virtserialport,chardev=c0,name=org.test.0 \
  -chardev qemu-vdagent,id=vdagent,clipboard=on \
  -device virtserialport,chardev=vdagent,name=com.redhat.spice.0
```

The guest runs `spice-vdagentd` and, in the X session, `spice-vdagent`. The
agent gives QEMU the guest's clipboard; the display QEMU shows must hand it to
the host. VNC and D-Bus displays do; `-display gtk` only in a QEMU built with
`--enable-gtk-clipboard` (the Ubuntu 8.2.2 package is not).

Test: the `virtio_port_*` conformance cases.

## Session chaos (coherence)

The old `smoke-session-chaos` target is gone; run the same awkward but legal
commands from getty manually:

- `cat` / `head` on `/dev/null`, `/dev/zero`, `/dev/urandom`, write to `/dev/full`
- stderr redirect (`2>/home/...`)
- pipes (soft set — may `^C` on hang)
- `/proc/*`, `ps`, `mount`
- `doas` + tmpfs mount/umount under `$HOME`
- virtio-9p mount, read host marker, write guest file, umount (host must see file)

Hard fail: panic, `KERNEL_UACCESS_FAULT`, `STACK_TOP_OVERRUN`,
`CONSOLE_SESSION_SEGV`, missing prompt, missing 9p host file after umount.

**Notes from 2026-09-02 runs:** unprivileged `/tmp` may deny writes on packed
MINIX root — use `$HOME`. Mounts need `doas` (wheel password). HMP sendkey
automation can trip ash `STACK_TOP_OVERRUN` under load; prefer
`smoke-hostshare-9p` for a focused 9p gate, and manual GTK for exploratory chaos.

## Honesty / traps

| Topic | Note |
|-------|------|
| Stale ISO | Rebuild `kernel-x64.iso` (`make ir0`) and md5-match the extracted kernel |
| Legacy virtio | Not driven: QEMU's default transitional devices are bound through their modern interface; `disable-modern=on` leaves a device without a driver |
| Serial vs VGA | Smoke tags on `/dev/serial` may look “stuck” to the prompt in combined logs |
| Pipe soft hangs | Soft set in chaos may `^C` and skip — same flake class as the old pipe-stress smoke |
| virtiofs | Not implemented; do not document as working |

## Related

- [`HOSTSHARE_PRODUCT.md`](HOSTSHARE_PRODUCT.md) — drop ELF → guest exec  
- [`USERSPACE.md`](USERSPACE.md) — ISD disk / firstboot  
- [`uaccess.md`](uaccess.md) — why `KERNEL_UACCESS_FAULT` is fatal in session soaks  
- [`BACKLOG_REMAINING.md`](BACKLOG_REMAINING.md) — F0/F8 virtio status rows  
