# SPDX-License-Identifier: GPL-3.0-only
#
# PC platform devices (x86-64): i8259 PIC, i8042 PS/2, PIT, local
# APIC, ACPI power management, CMOS RTC, 16550 COM ports, PC speaker, ISA
# sound and DMA, ATA, and the PCI devices probed through configuration
# mechanism #1 (AHCI, NVMe, NICs, USB host, virtio-9p). Their boot entries
# are registered by arch/x86-64/sources/boot_drivers.c. The root Makefile
# includes exactly one scripts/make/platform/<platform>.mk; generic code
# never names these devices.

PLATFORM_OBJS = \
	drivers/irq/i8259.o \
	drivers/input/ps2.o \
	drivers/input/ps2_keyboard.o \
	drivers/input/ps2_set1.o \
	drivers/input/ps2_mouse_pkt.o \
	drivers/timer/pit/pit.o \
	drivers/acpi/acpi_pm.o \
	drivers/serial/serial.o \
	drivers/tty/tty_drivers_pc.o \
	drivers/rtc/rtc_cmos.o \
	arch/x86-64/sources/pci_config.o \
	drivers/storage/ahci.o \
	drivers/storage/nvme.o

ifneq ($(CONFIG_ENABLE_MOUSE),n)
PLATFORM_OBJS += drivers/input/ps2_mouse.o
endif

ifneq ($(CONFIG_ENABLE_NETWORKING),n)
PLATFORM_OBJS += drivers/net/net_drivers_pc.o
ifneq ($(CONFIG_DRV_NIC_RTL8139),n)
PLATFORM_OBJS += drivers/net/rtl8139.o
endif
endif

# Sound Blaster 16 + Adlib OPL2 + ISA DMA
ifneq ($(CONFIG_ENABLE_SOUND),n)
PLATFORM_OBJS += \
	sound/audio_drivers.o \
	sound/audio_drivers_pc.o \
	sound/sound_blaster.o \
	sound/adlib.o \
	drivers/dma/dma.o
endif

# Bluetooth: the HCI stack reaches its controller over a COM port.
ifneq ($(CONFIG_ENABLE_BLUETOOTH),n)
# HCI, device, sysfs and init are Rust, inside libir0_kernel.a.
# bluetooth_iface.c keeps the public facade and hci_fops.
PLATFORM_OBJS += drivers/bluetooth/bluetooth_iface.o
else
PLATFORM_OBJS += drivers/bluetooth/bluetooth_iface_stub.o
endif

ifneq ($(CONFIG_ENABLE_USB_HOST),n)
# Enabled USB host is usb_host.rs inside libir0_kernel.a.
else
PLATFORM_OBJS += drivers/usb/usb_host.o
endif

ifneq ($(CONFIG_ENABLE_PC_SPEAKER),n)
PLATFORM_OBJS += drivers/char/pc_speaker.o
endif

ifneq ($(CONFIG_ENABLE_STORAGE_ATA),n)
PLATFORM_OBJS += \
	drivers/storage/ata.o \
	drivers/storage/ata_helpers.o
ifneq ($(CONFIG_ENABLE_STORAGE_ATA_BLOCK),n)
PLATFORM_OBJS += drivers/storage/ata_block.o
endif
endif

# The test image is larger than 4 MiB on purpose (tests/ktest/image_pad.c).
KERNEL_TEST_OBJS += tests/ktest/image_pad.o
