# IR0 runtime evidence

This directory contains screenshots captured from IR0/ISD sessions under QEMU.
They are evidence of a particular build and userspace image, not normative
interface documentation. Re-run the relevant smoke or guest probe before using
an image as release evidence.

| Capture | Scope |
|---|---|
| `isd-firstboot.png` | ISD first-boot account flow |
| `isd-shell-session.png` | BusyBox shell, `uname`, privilege elevation |
| `isd-vi-editor.png` | BusyBox `vi` in the guest |
| `isd-top.png` | runit, `runsvdir`, `ash` and process activity |
| `isd-doom.png` | framebuffer and input path |
| `isd-x11-desktop.png` | upstream X11/TinyX session |
| `isd-nano-desktop.png` | X11 desktop with `nano` in `xterm` |
| `isd-panic-gtk.png` | classified panic presentation on GTK framebuffer |

Build-tool artwork remains under `scripts/kconfig/assets/`; it is not mixed
with runtime evidence.

## Gallery

### ISD shell and tools

![ISD first boot](isd-firstboot.png)

![ISD shell session](isd-shell-session.png)

![BusyBox vi](isd-vi-editor.png)

![BusyBox top](isd-top.png)

### Graphics and fault presentation

![Doom framebuffer session](isd-doom.png)

![X11 desktop](isd-x11-desktop.png)

![X11 desktop with nano](isd-nano-desktop.png)

![Kernel panic presentation](isd-panic-gtk.png)
