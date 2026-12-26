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

## Tamaño de pantalla de virtio-gpu

La pantalla del host es el modo preferido de `Virtual-1`; la siguen los tamaños
VESA estándar, porque IR0 no lee el EDID. Cuando el host cambia la pantalla
(`VIRTIO_GPU_EVENT_DISPLAY`), el hilo `virtio_gpu` vuelve a pedir el tamaño y
manda el uevent `change` de `card0` con `HOTPLUG=1`, como Linux. Qué hacer con
él es cosa del escritorio: Xorg lista el modo nuevo, y lo toma `xrandr --output
Virtual-1 --auto` o un demonio de configuración. La consola de texto conserva su
tamaño.

La ventana de QEMU dice cuánto mide:

| Pantalla | Tamaño que recibe el guest |
|----------|----------------------------|
| `-display none`, VNC, SDL | `xres`x`yres` del dispositivo (1280x800) hasta que el visor la redimensiona |
| `-display gtk` | su ventana, 640x480 al abrir; un guest Linux recibe lo mismo |

Por eso `make run` abre una ventana SDL (`IR0_DISPLAY=gtk` para la otra).

Pruebas: `drm_display_hotplug` (conformance), `make smoke-x86-boot-screen`.

## Chaos de sesión

`make smoke-session-chaos`: login + `/dev/*` + pipes + tmpfs + 9p R/W.
Falla con panic / `KERNEL_UACCESS_FAULT` / SEGV de sesión / sin prompt.

Detalle completo: [`../virtio.md`](../virtio.md).
