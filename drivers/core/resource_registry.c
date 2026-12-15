
/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Resource registry implementation
 * Copyright (C) 2025  Iván Rodriguez
 *
 * Data comes only from driver registration; no hardcoded tables here.
 */

#include <ir0/resource_registry.h>
#include <string.h>

#define MAX_IOPORT_ENTRIES 32
#define MAX_MMIO_ENTRIES   16

struct ioport_entry {
    uint16_t start;
    uint16_t end;
    char name[RESOURCE_NAME_MAX];
};

struct mmio_entry {
    uint64_t start;
    uint64_t end;
    char name[RESOURCE_NAME_MAX];
};

static struct ioport_entry s_ioport_list[MAX_IOPORT_ENTRIES];
static int s_ioport_count;

static struct mmio_entry s_mmio_list[MAX_MMIO_ENTRIES];
static int s_mmio_count;

static void resource_set_name(char *dst, const char *src)
{
    size_t len = strlen(src);

    if (len >= RESOURCE_NAME_MAX)
        len = RESOURCE_NAME_MAX - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}


static int resource_name_eq(const char *stored, const char *name)
{
    if (!stored || !name)
        return 0;
    /*
     * Compare the same prefix that resource_set_name() stores, so a caller
     * can unregister with the original long name even though it was
     * truncated at registration.
     */
    return strncmp(stored, name, RESOURCE_NAME_MAX - 1) == 0;
}

void resource_register_ioport(uint16_t start, uint16_t end, const char *name)
{
    if (!name || s_ioport_count >= MAX_IOPORT_ENTRIES)
        return;
    s_ioport_list[s_ioport_count].start = start;
    s_ioport_list[s_ioport_count].end = end;
    resource_set_name(s_ioport_list[s_ioport_count].name, name);
    s_ioport_count++;
}

int resource_unregister_ioport(uint16_t start, uint16_t end, const char *name)
{
    int i;

    if (!name)
        return -ENOENT;
    for (i = 0; i < s_ioport_count; i++)
    {
        if (s_ioport_list[i].start != start ||
            s_ioport_list[i].end != end ||
            !resource_name_eq(s_ioport_list[i].name, name))
            continue;
        for (int j = i; j + 1 < s_ioport_count; j++)
            s_ioport_list[j] = s_ioport_list[j + 1];
        s_ioport_count--;
        return 0;
    }
    return -ENOENT;
}

void resource_foreach_ioport(int (*cb)(uint16_t start, uint16_t end, const char *name, void *ctx), void *ctx)
{
    if (!cb)
        return;
    for (int i = 0; i < s_ioport_count; i++)
    {
        if (cb(s_ioport_list[i].start, s_ioport_list[i].end, s_ioport_list[i].name, ctx) != 0)
            break;
    }
}

void resource_register_mmio(uint64_t start, uint64_t end, const char *name)
{
    if (!name || s_mmio_count >= MAX_MMIO_ENTRIES)
        return;
    s_mmio_list[s_mmio_count].start = start;
    s_mmio_list[s_mmio_count].end = end;
    resource_set_name(s_mmio_list[s_mmio_count].name, name);
    s_mmio_count++;
}

int resource_unregister_mmio(uint64_t start, uint64_t end, const char *name)
{
    int i;

    if (!name)
        return -ENOENT;
    for (i = 0; i < s_mmio_count; i++)
    {
        if (s_mmio_list[i].start != start ||
            s_mmio_list[i].end != end ||
            !resource_name_eq(s_mmio_list[i].name, name))
            continue;
        for (int j = i; j + 1 < s_mmio_count; j++)
            s_mmio_list[j] = s_mmio_list[j + 1];
        s_mmio_count--;
        return 0;
    }
    return -ENOENT;
}

void resource_foreach_mmio(int (*cb)(uint64_t start, uint64_t end, const char *name, void *ctx), void *ctx)
{
    if (!cb)
        return;
    for (int i = 0; i < s_mmio_count; i++)
    {
        if (cb(s_mmio_list[i].start, s_mmio_list[i].end, s_mmio_list[i].name, ctx) != 0)
            break;
    }
}
