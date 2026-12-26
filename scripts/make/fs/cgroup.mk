# SPDX-License-Identifier: GPL-3.0-only
# cgroup2: the cgroup v2 hierarchy as a filesystem, usually on /sys/fs/cgroup.
# No Kconfig symbol; its core is Rust (kernel/cgroup/cgroup.rs).
fs-obj-y += fs/cgroup/cgroup.o
fs-type-y += cgroup2_fs_type
