/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <config.h>
#define IR0_TASK_MM_ROOT_FIELD cr3
#define IR0_TASK_IP_FIELD rip
#define IR0_TASK_SP_FIELD rsp
#define IR0_TASK_RETVAL_FIELD rax
#define IR0_TASK_FLAGS_FIELD rflags
#define IR0_TASK_FP_FIELD rbp
#define IR0_TASK_ARG0_FIELD rdi
#define IR0_TASK_ARG1_FIELD rsi
#define IR0_TASK_ARG2_FIELD rdx
#define IR0_TASK_GET_CODE_SEG(t) ((t) ? (t)->arch.cs : 0)
#define IR0_TASK_SET_CODE_SEG(t,v) do { if (t) (t)->arch.cs = (v); } while (0)
#define IR0_TASK_GET_STACK_SEG(t) ((t) ? (t)->arch.ss : 0)
#define IR0_TASK_SET_STACK_SEG(t,v) do { if (t) (t)->arch.ss = (v); } while (0)
/* DS, ES, FS and GS are the program's and do not change with the mode. */
#define IR0_TASK_SET_USER_STATE(t) do { (t)->arch.cs=USER_CODE_SEL; (t)->arch.ss=USER_DATA_SEL; } while (0)
#define IR0_TASK_SET_KERNEL_STATE(t) do { (t)->arch.cs=KERNEL_CODE_SEL; (t)->arch.ss=KERNEL_DATA_SEL; } while (0)
#define IR0_TASK_RETURN_STATE_IS_USER(t) ((t) && (((t)->arch.cs & 3u) != 0u))
