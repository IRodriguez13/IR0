/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: posix_acl.c
 * Description: POSIX ACL permission and xattr codec (Linux fs/posix_acl.c).
 */

#include <ir0/posix_acl.h>

#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <ir0/errno.h>
#include <string.h>

#define ACL_XATTR_HDR 4
#define ACL_XATTR_ENT 8

static uint16_t le16(const void *p)
{
	const uint8_t *b = p;

	return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static uint32_t le32(const void *p)
{
	const uint8_t *b = p;

	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
	       ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void put_le16(void *p, uint16_t v)
{
	uint8_t *b = p;

	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
}

static int acl_count(size_t size)
{
	if (size < ACL_XATTR_HDR)
		return -1;
	size -= ACL_XATTR_HDR;
	if (size % ACL_XATTR_ENT)
		return -1;
	return (int)(size / ACL_XATTR_ENT);
}

size_t posix_acl_xattr_bytes(int count)
{
	if (count < 0)
		return 0;
	return (size_t)ACL_XATTR_HDR + (size_t)count * ACL_XATTR_ENT;
}

static const uint8_t *acl_entry(const void *acl, int i)
{
	return (const uint8_t *)acl + ACL_XATTR_HDR + (size_t)i * ACL_XATTR_ENT;
}

static uint8_t *acl_entry_w(void *acl, int i)
{
	return (uint8_t *)acl + ACL_XATTR_HDR + (size_t)i * ACL_XATTR_ENT;
}

int posix_acl_xattr_valid(const void *acl, size_t acl_len)
{
	int count;
	int i;
	int state = ACL_USER_OBJ;
	int needs_mask = 0;

	if (!acl)
		return -EINVAL;
	if (le32(acl) != POSIX_ACL_XATTR_VERSION)
		return -EINVAL;
	count = acl_count(acl_len);
	if (count < 1)
		return -EINVAL;
	for (i = 0; i < count; i++)
	{
		const uint8_t *e = acl_entry(acl, i);
		uint16_t tag = le16(e);
		uint16_t perm = le16(e + 2);

		if (perm & ~(ACL_READ | ACL_WRITE | ACL_EXECUTE))
			return -EINVAL;
		switch (tag)
		{
		case ACL_USER_OBJ:
			if (state != ACL_USER_OBJ)
				return -EINVAL;
			state = ACL_USER;
			break;
		case ACL_USER:
			if (state != ACL_USER)
				return -EINVAL;
			needs_mask = 1;
			break;
		case ACL_GROUP_OBJ:
			if (state != ACL_USER)
				return -EINVAL;
			state = ACL_GROUP;
			break;
		case ACL_GROUP:
			if (state != ACL_GROUP)
				return -EINVAL;
			needs_mask = 1;
			break;
		case ACL_MASK:
			if (state != ACL_GROUP)
				return -EINVAL;
			state = ACL_OTHER;
			break;
		case ACL_OTHER:
			if (state == ACL_OTHER ||
			    (state == ACL_GROUP && !needs_mask))
			{
				state = 0;
				break;
			}
			return -EINVAL;
		default:
			return -EINVAL;
		}
	}
	return state == 0 ? 0 : -EINVAL;
}

int posix_acl_map_ids(void *acl, size_t acl_len, uint32_t (*map_uid)(uint32_t),
		      uint32_t (*map_gid)(uint32_t))
{
	int count = acl_count(acl_len);
	int ret = 0;
	int i;

	for (i = 0; i < count; i++)
	{
		uint8_t *e = acl_entry_w(acl, i);
		uint16_t tag = le16(e);
		uint32_t id;

		if (tag != ACL_USER && tag != ACL_GROUP)
			continue;
		id = le32(e + 4);
		id = tag == ACL_USER ? map_uid(id) : map_gid(id);
		if (id == UINT32_MAX)
			ret = -EINVAL;
		put_le16(e + 4, (uint16_t)id);
		put_le16(e + 6, (uint16_t)(id >> 16));
	}
	return ret;
}

int posix_acl_equiv_mode(const void *acl, size_t acl_len, mode_t *mode,
			 int *not_equiv)
{
	int count;
	int i;
	mode_t bits = 0;
	int extra = 0;
	int ret;

	ret = posix_acl_xattr_valid(acl, acl_len);
	if (ret != 0)
		return ret;
	count = acl_count(acl_len);
	for (i = 0; i < count; i++)
	{
		const uint8_t *e = acl_entry(acl, i);
		uint16_t tag = le16(e);
		uint16_t perm = le16(e + 2);

		switch (tag)
		{
		case ACL_USER_OBJ:
			bits |= (mode_t)(perm & 7) << 6;
			break;
		case ACL_GROUP_OBJ:
			bits |= (mode_t)(perm & 7) << 3;
			break;
		case ACL_OTHER:
			bits |= (mode_t)(perm & 7);
			break;
		case ACL_MASK:
			bits = (mode_t)((bits & ~0070) | ((perm & 7) << 3));
			extra = 1;
			break;
		case ACL_USER:
		case ACL_GROUP:
			extra = 1;
			break;
		default:
			return -EINVAL;
		}
	}
	if (mode)
		*mode = (*mode & ~0777) | bits;
	if (not_equiv)
		*not_equiv = extra;
	return 0;
}

int posix_acl_chmod_masq(void *acl, size_t acl_len, mode_t mode)
{
	int count;
	int i;
	uint8_t *group_obj = NULL;
	uint8_t *mask_obj = NULL;
	int ret;

	ret = posix_acl_xattr_valid(acl, acl_len);
	if (ret != 0)
		return ret;
	count = acl_count(acl_len);
	for (i = 0; i < count; i++)
	{
		uint8_t *e = acl_entry_w(acl, i);
		uint16_t tag = le16(e);

		switch (tag)
		{
		case ACL_USER_OBJ:
			put_le16(e + 2, (uint16_t)((mode >> 6) & 7));
			break;
		case ACL_USER:
		case ACL_GROUP:
			break;
		case ACL_GROUP_OBJ:
			group_obj = e;
			break;
		case ACL_MASK:
			mask_obj = e;
			break;
		case ACL_OTHER:
			put_le16(e + 2, (uint16_t)(mode & 7));
			break;
		default:
			return -EIO;
		}
	}
	if (mask_obj)
		put_le16(mask_obj + 2, (uint16_t)((mode >> 3) & 7));
	else if (group_obj)
		put_le16(group_obj + 2, (uint16_t)((mode >> 3) & 7));
	else
		return -EIO;
	return 0;
}

int posix_acl_permission(const struct ir0_task_cred *cred, const stat_t *st,
			 const void *acl, size_t acl_len, int mask)
{
	int count;
	int i;
	int found = 0;
	unsigned int want = 0;
	const uint8_t *matched = NULL;
	int use_mask = 0;
	int ret;

	if (!cred || !st)
		return -EACCES;
	ret = posix_acl_xattr_valid(acl, acl_len);
	if (ret != 0)
		return ret;
	if (mask & ACCESS_READ)
		want |= ACL_READ;
	if (mask & ACCESS_WRITE)
		want |= ACL_WRITE;
	if (mask & ACCESS_EXEC)
		want |= ACL_EXECUTE;
	count = acl_count(acl_len);
	for (i = 0; i < count; i++)
	{
		const uint8_t *e = acl_entry(acl, i);
		uint16_t tag = le16(e);
		uint16_t perm = le16(e + 2);
		uint32_t id = le32(e + 4);

		switch (tag)
		{
		case ACL_USER_OBJ:
			if (cred->euid == st->st_uid)
			{
				matched = e;
				goto check_perm;
			}
			break;
		case ACL_USER:
			if (cred->euid == id)
			{
				matched = e;
				use_mask = 1;
				goto check_mask;
			}
			break;
		case ACL_GROUP_OBJ:
			if (cred_in_group(cred, st->st_gid))
			{
				found = 1;
				if ((perm & want) == want)
				{
					matched = e;
					use_mask = 1;
					goto check_mask;
				}
			}
			break;
		case ACL_GROUP:
			if (cred_in_group(cred, id))
			{
				found = 1;
				if ((perm & want) == want)
				{
					matched = e;
					use_mask = 1;
					goto check_mask;
				}
			}
			break;
		case ACL_MASK:
			break;
		case ACL_OTHER:
			if (found)
				return -EACCES;
			matched = e;
			goto check_perm;
		default:
			return -EINVAL;
		}
	}
	return -EACCES;

check_mask:
	if (use_mask)
	{
		for (i = 0; i < count; i++)
		{
			const uint8_t *e = acl_entry(acl, i);

			if (le16(e) == ACL_MASK)
			{
				if (((le16(matched + 2) & le16(e + 2) & want) ==
				     want))
					return 0;
				return -EACCES;
			}
		}
	}
check_perm:
	if ((le16(matched + 2) & want) == want)
		return 0;
	return -EACCES;
}
