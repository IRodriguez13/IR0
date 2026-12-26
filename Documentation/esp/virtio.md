# Virtio en IR0 (QEMU)

> **Última verificación:** 2026-09-02  
> **Fuente de verdad:** [`../virtio.md`](../virtio.md), `make smoke-hostshare-9p`,
> `make smoke-session-chaos`, `make smoke-nic-reach-virtio`

virtio-blk, virtio-9p, virtio-gpu, virtio-net y virtio-console usan el núcleo virtio 1.x en
Rust: sólo dispositivos modernos (los transicionales de QEMU se manejan por su
interfaz moderna), por interrupciones (MSI-X en PCI, o la línea INTx
compartida si el dispositivo no lo tiene; línea del GIC en virtio-mmio):

| Dispositivo | En el guest | Para qué |
|-------------|-------------|----------|
| **virtio-9p-pci** | `mount -t 9p ir0share /mnt/host` | Directorio del host ↔ archivos guest |
| **virtio-net** (`-pci` / `-device`) | `eth<n>` | La NIC en arm64 `virt`; en x86-64 alternativa a RTL8139 y e1000 |

Fuera de alcance: virtiofs/FUSE, virtio-blk como root, VirtualBox shares.

## 9p rápido

```bash
SHARE=/tmp/ir0-share; mkdir -p "$SHARE"
# QEMU: -fsdev local,id=ir0fs,path=$SHARE,security_model=none
#       -device virtio-9p-pci,fsdev=ir0fs,mount_tag=ir0share,disable-legacy=on
```

Guest:

```sh
mkdir -p /mnt/host
mount -t 9p ir0share /mnt/host
echo guest_ok >/mnt/host/from_guest.txt
umount /mnt/host
```

Gates: `make smoke-hostshare-9p`, `make smoke-session-chaos`.

## Red virtio

`make smoke-nic-reach-virtio` → `F8_NIC_REACH_OK` + `NIC_PING_REPLY_OK`.

## Puertos virtio-console (canales con el host, portapapeles)

`/dev/vportNpM` es el puerto M del dispositivo N; su nombre está en
`/sys/class/virtio-ports/vportNpM/name` y udev crea `/dev/virtio-ports/<nombre>`.
Sin terminal `hvc`. El portapapeles usa `-chardev qemu-vdagent,clipboard=on` con
el puerto `com.redhat.spice.0` y `spice-vdagent` en el guest; la pantalla de QEMU
tiene que pasarlo al host (VNC y D-Bus sí; GTK sólo si se compiló con
`--enable-gtk-clipboard`; el paquete 8.2.2 de Ubuntu no lo está).

## Chaos de sesión

`make smoke-session-chaos`: login + `/dev/*` + pipes + tmpfs + 9p R/W.
Falla con panic / `KERNEL_UACCESS_FAULT` / SEGV de sesión / sin prompt.

Detalle completo: [`../virtio.md`](../virtio.md).
