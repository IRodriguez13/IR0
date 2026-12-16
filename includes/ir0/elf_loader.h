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

int kexecve(const char *path, char *const argv[], char *const envp[]);
/*
 * Replace the calling task's image with the file at @path, which the caller
 * named @filename. 0: the new image is ready to enter. -errno: the old one is
 * intact. 1: it is gone and the new one cannot run, so the task must end.
 */
int exec_replace_current(const char *path, const char *filename,
			 char *const argv[], char *const envp[]);
int64_t sys_exec(const char *pathname, char *const argv[], char *const envp[]);
int64_t sys_execveat(int dirfd, const char *pathname, char *const argv[],
		     char *const envp[], int flags);
