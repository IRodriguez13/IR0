# SPDX-License-Identifier: GPL-3.0-only
# mqueue: the POSIX message queues of an IPC namespace, at /dev/mqueue.
# Like Linux it lives with the queues in ipc/; no Kconfig symbol.
fs-obj-y += ipc/mqueue_fs.o
fs-type-y += mqueue_fs_type
