# IR0 Driver Subsystem

> **Last verified:** 2026-11-07
> **Source of truth:** `drivers/init_drv.c`, `drivers/net/bcmgenet.c`, `drivers/sound/sound_blaster.c`, `arch/x86-64/sources/interrupt/isr_handlers.c`, `scripts/run_qemu.sh`

IR0 uses a centralized registry and bootstrap path for core and optional drivers.

## Registry and Bootstrap

- Registry API: `includes/ir0/driver.h`, implementation in `drivers/core/driver_registry.c`.
- Bootstrap orchestration: `drivers/init_drv.c` and `drivers/driver_bootstrap.c`.
- `init_all_drivers()` is the single runtime entry point for staged init.
- Config-selected boot drivers are gated by `CONFIG_INIT_*` options.

## Main Driver Families

- Input: PS/2 controller, keyboard, mouse.
- Timers: PIT, RTC, HPET, LAPIC, clock abstraction.
- Storage: IDE and AHCI in Rust (`drivers/storage/ata/`: `ata_piix.rs`,
  `ahci.rs` over `libata.rs`), NVMe in C. IDE does bus master DMA (SFF-8038i:
  PIIX, ICH) and falls back to PIO; AHCI runs one DMA command per port. Both
  wait for the interrupt, poll when it does not arrive, and reset and retry a
  command that fails. Disks are `hda`..`hdd` and `sda`.. (`smoke-x86-sata-root`,
  `smoke-x86-ata-slow-device`, `tests/host/rust_ata.c`)
- Network: RTL8139, Intel 82540EM/82545EM/82574L (`drivers/net/e1000.rs`: the
  default card of QEMU, VirtualBox and VMware) and virtio-net on x86-64. ARM64 Raspberry Pi 4 uses BCM2711
  GENET v5 (`drivers/net/bcmgenet.c`, `CONFIG_DRV_NIC_BCMGENET`) with FDT
  `brcm,bcm2711-genet-v5`, DMA burst `0x08`, PHY@1 `rgmii-rxid`. Probe is honest:
  missing FDT node logs `GENET_PROBE_ABSENT`; hardware L2/ARP/ICMP is **BLOCKED**
  until a real RPi4 or QEMU GENET model is available. Raspberry Pi 3 LAN9514
  remains blocked pending DWC2+USB.
- Audio: Sound Blaster, Adlib, PC speaker.
- Video/console: typewriter, console backend, VBE path.
- Serial: UART logging/control path.
- Bluetooth: HCI and related support path.

## User-Facing Integration

- Devices surface through `/dev` nodes.
- Driver status surfaces through `/proc/drivers`.
- Boot emits `KLOG_EVENT_DRIVER_PROBE_RESULT` per registered driver and a
  `KLOG_EVENT_DRIVER_SUMMARY` line (`ready/absent/deferred/unsupported/failed`)
  plus smoke tag `DRIVER_SUMMARY_OK` — see [`KLOG.md`](KLOG.md).

## Strengths

- Driver lifecycle is now easier to reason about due to unified bootstrap.
- Menuconfig-gated init reduces accidental startup of disabled hardware paths.
- Registry introspection improves runtime debugging and bring-up visibility.

## ALSA (`/dev/snd`)

- Core: `drivers/sound/core/` (Rust). `pcm.rs` has the stream (state machine,
  positions, waiting), `params.rs` the configuration space, `pcm_dev.rs`,
  `control.rs` and `timer.rs` the devices, `mod.rs` the cards with
  `/sys/class/sound` and `/proc/asound`.
- A driver gives `add_card()` a `PcmOps` for each stream (`hardware`,
  `prepare`, `trigger`, `pointer`), an `ElemOps` for its volumes, and calls
  `Stream::period_elapsed()` from its interrupt. It never sees a user address
  or an ioctl.
- `drivers/sound/hda/` is Intel HDA (`-device intel-hda -device hda-duplex` in
  QEMU): `mod.rs` the controller, `codec.rs` the way through the codec from a
  converter to a pin. `make smoke-x86-sound` records what it plays.
- `control.rs` has the elements of the card, `made.rs` those that programs add
  (alsa-lib keeps there a volume that it scales itself).
- `drivers/sound/dummy.rs` is a card without hardware (Linux snd-dummy), only
  there with `snd_dummy.enable=1`; the conformance runs boot with it.
- Not there: linked streams (LINK), non-interleaved access, read(2) and
  write(2) on a PCM, ioctls of 32-bit programs, the global
  timer.

## Audio (SB16 / Adlib)

- Sources: `drivers/sound/sound_blaster.c`, `drivers/sound/adlib.c`.
- Class: `includes/ir0/audio.h` (`struct audio_device` + `struct audio_device_ops`, `AUDIO_F_*` feature flags); core `drivers/sound/audio.c`. Drivers export one `struct audio_driver` listed in `drivers/sound/audio_drivers_pc.c`; `audio_probe_drivers()` runs them. `/dev/audio` (`fs/devfs_audio.c`) calls only the class API.
- Successful SB16 DSP probe emits `klog_smoke("SB16_DSP_OK")` and logs DSP version.
- **Playback (2026-09-01):** `sb16_play_pcm()` copies PCM into static ping-pong buffers (8192 B max, identity-mapped). DMA is programmed **before** `SB16_DSP_PLAY_8BIT` (0x14). Buffers are never `kfree`'d while DMA may still reference them (fixes Doom-class UAF on `/dev/audio` writes).
- **IRQ:** PIC IRQ **5** → `sb16_irq_handler()` in `arch/x86-64/sources/interrupt/isr_handlers.c` (ack DSP data port, clears `sb16_hw_playing`). Registered with `resource_register_irq(5, "sb16")` on successful probe.
- QEMU 8+ needs an audiodev before the ISA device.
- Interactive (`make run` / Doom GUI): audio is **opt-in** with `IR0_AUDIO=1`
  (`IR0_AUDIO=1 make run`). Default backend is PulseAudio; override with
  `QEMU_AUDIO_BACKEND=alsa|sdl|pipewire|none`.
- Automated/host runs leave audio off by default, so CI does not require a mixer.
- Gate is **SB16 DSP detect**; Adlib may still report ABSENT on some QEMU builds
  (logged as note, not a fail).
