/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: posix_acl.h
 * Description: POSIX.1e access ACL checks and the xattr encoding
 *              (Linux fs/posix_acl.c, posix_acl_xattr.h).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <ir0/cred.h>
#include <ir0/stat.h>

/* Bytes of a POSIX ACL xattr with @count entries, or 0 if @count < 0. */
size_t posix_acl_xattr_bytes(int count);

/*
 * posix_acl_permission - Linux posix_acl_permission() on the xattr blob
 * @acl of @acl_len. 0 or -EACCES/-EINVAL.
 */
int posix_acl_permission(const struct ir0_task_cred *cred, const stat_t *st,
			 const void *acl, size_t acl_len, int mask);

/* 0 if @acl is a valid access or default ACL xattr, else -EINVAL. */
int posix_acl_xattr_valid(const void *acl, size_t acl_len);

/*
 * The ids of the named users and groups of @acl through @map_uid and @map_gid,
 * in place. -EINVAL when one gave (uint32_t)-1, with all of them done. Not a
 * check of @acl: what is not one is left alone.
 */
int posix_acl_map_ids(void *acl, size_t acl_len, uint32_t (*map_uid)(uint32_t),
		      uint32_t (*map_gid)(uint32_t));

/*
 * Mode bits implied by @acl (Linux posix_acl_equiv_mode()). *@not_equiv
 * is 1 when named users, groups or a mask are present.
 */
int posix_acl_equiv_mode(const void *acl, size_t acl_len, mode_t *mode,
			 int *not_equiv);

/*
 * Rewrite USER_OBJ, GROUP_OBJ/MASK and OTHER of @acl from @mode
 * (Linux __posix_acl_chmod_masq()). @acl is modified in place.
 */
int posix_acl_chmod_masq(void *acl, size_t acl_len, mode_t mode);
