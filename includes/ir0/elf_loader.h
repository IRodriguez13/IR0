/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: elf_loader.h
 * Description: ELF exec/load public API facade.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <stddef.h>

struct process;

/*
 * The headers of a 32-bit ELF file as Elf64_Ehdr and Elf64_Phdr (fs/elf32.rs).
 * They return the bytes written, or -ENOEXEC when they are none.
 */
int elf32_widen_ehdr(const uint8_t *in, size_t in_len, uint8_t *out,
		     size_t out_len);
int elf32_widen_phdrs(const uint8_t *in, size_t in_len, uint8_t *out,
		      size_t out_len);

int kexecve(const char *path, char *const argv[], char *const envp[]);
/*
 * Replace the calling task's image with the file at @path, which the caller
 * named @filename. 0: the new image is ready to enter. -errno: the old one is
 * intact. 1: it is gone and the new one cannot run, so the task must end.
 */
struct path;
/* @path begins at @dir (<ir0/fs_struct.h>). */
int exec_replace_current(const struct path *dir, const char *path,
			 const char *filename,
			 char *const argv[], char *const envp[]);
int64_t sys_exec(const char *pathname, char *const argv[], char *const envp[]);
int64_t sys_execveat(int dirfd, const char *pathname, char *const argv[],
		     char *const envp[], int flags);
