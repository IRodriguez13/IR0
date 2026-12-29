/* SPDX-License-Identifier: GPL-3.0-only */
/* The user's segment registers and the tables they select from. */

#pragma once

#include <stdint.h>

struct mm_struct;
struct task;

/* The LDT of the running CPU follows @mm (NULL: none). IRQs off. */
void ldt_switch(struct mm_struct *mm);
/* The descriptor @sel selects in @mm's LDT, or 0. */
uint64_t ldt_descriptor(const struct mm_struct *mm, uint16_t sel);

struct user_desc;
/* The request that clears an entry (Linux LDT_empty()). */
int user_desc_empty(const struct user_desc *info);
/* The ring 3 code or data descriptor @info asks for; @oldmode: without AVL. */
uint64_t user_desc_pack(const struct user_desc *info, int oldmode);

/* DS, ES, FS, GS and the user bases of FS and GS. IRQs off. */
void segments_save(struct task *t);
void segments_switch(struct task *prev, struct task *next);

/* Slots of user_regs_struct after the frame's (Linux asm/user_64.h). */
enum
{
	USER_REGS_CS = 17,
	USER_REGS_SS = 20,
	USER_REGS_FS_BASE = 21,
	USER_REGS_GS_BASE = 22,
	USER_REGS_DS = 23,
	USER_REGS_ES = 24,
	USER_REGS_FS = 25,
	USER_REGS_GS = 26,
};

/*
 * Those of @t, that is current or does not run, in the user_regs_struct
 * @regs, and back for one that does not run: -EIO, and nothing changes, when
 * @regs has a value Linux refuses.
 */
void segments_get_regs(const struct task *t, uint64_t *regs);
int segments_set_regs(struct task *t, const uint64_t *regs);
/* @child, that has not run, starts with those of @parent, the current task. */
void segments_fork(struct task *child, struct task *parent);
/* Current @t's TLS descriptor @entry, of the GDT, becomes @desc. */
void segments_set_tls(struct task *t, unsigned int entry, uint64_t desc);
/* DS and ES again, where they select from the LDT, that has changed. */
void segments_refresh_ldt(void);

/* DS and ES of a task without any become the flat data segment. */
void segments_start_ia32(struct task *t);
/*
 * What a signal frame of i386 gives back to current @t, any of them forged
 * (Linux reload_segments()): one that selects nothing is null.
 */
void segments_restore_ia32(struct task *t, uint16_t ds, uint16_t es,
			   uint16_t fs, uint16_t gs);

/*
 * The TLS of a thread the 32-bit clone(2) makes, in one of its three entries
 * of the GDT; @t has not run yet (Linux set_new_tls()).
 */
int set_new_tls_ia32(struct task *t, const struct user_desc *u_info);

/* The TLS entry @entry of @t, as the program gave it. */
void tls_get_desc(const struct task *t, unsigned int entry,
		  struct user_desc *info);
/* set_thread_area(2) and get_thread_area(2) of the 32-bit ABI (tls.c). */
int64_t sys_set_thread_area(struct user_desc *u_info);
int64_t sys_get_thread_area(struct user_desc *u_info);
