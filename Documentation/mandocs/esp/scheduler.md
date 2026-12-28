# Planificador de IR0

> **Última verificación:** 2026-11-09
> **Fuente de verdad:** `includes/ir0/sched.h`, `sched/core.h`, `sched/core.c`, `sched/cfs.c`, `sched/prio.c`

| Campo | Valor |
|-------|-------|
| Versión | 0.3 |
| Fase IR0 | T0 |
| Estado | stable |
| Depende de | process, memory |
| Página man | IR0-scheduler (sección 7) |
| Fuentes principales | `includes/ir0/sched.h`, `sched/core.h`, `sched/core.c`, `sched/cfs.c`, `sched/prio.c`, `arch/x86-64/asm/context/switch_x64.asm`, `drivers/timer/clock_system.c` |

## 1. Visión general

IR0 planifica procesos mediante una **fachada portable**, un **núcleo** y
**un archivo de política** enlazado según `CONFIG_SCHEDULER`. El valor por defecto es **CFS** (`cfs`);
`prio` (bandas de prioridad) y `rr` (round-robin) siguen disponibles. Se elige
en menuconfig o con `IR0_SCHEDULER` en `config.h`. Planificación **un CPU**; una tarea en userspace se desaloja al vencer el quantum, en el retorno de la interrupción (`irqentry_exit_to_user_mode()`).

El código de arranque es la tarea idle del CPU de arranque
(`boot_sched_start()`, `init_task` en Linux): todo cambio deja una tarea que
puede volver.
El código portable **no** embebe `iretq`.

## 2. Arquitectura interna

| Pieza | Rol |
|-------|-----|
| `includes/ir0/sched.h` | API portable (sin `<sched/…>`) |
| `sched/core.c` | `schedule()`, `sched_switch_to()`, `sched_take_resched()` |
| `sched/core.h` | Contrato privado núcleo/política (`sched_pick_next`, `rq_lock`/`rq_unlock`) |
| `sched/rt.c` | `SCHED_FIFO` y `SCHED_RR`, por encima de la política enlazada |
| `sched/syscalls.c` | `sched_*(2)`, `setpriority(2)`, afinidad |
| `sched/cfs.c` | Política CFS predeterminada |
| `sched/prio.c` | Política de prioridad alternativa |
| `sched/switch/context_switch.c` | `switch_to(prev, next)` → `__switch_to()` de la arquitectura |

La política seleccionada se enlaza como un único objeto desde `sched/<policy>.c`;
CFS es la predeterminada, con prioridad y round-robin como alternativas.

## 3. Flujo

`schedule()` → `sched_pick_next()` de la política → `sched_switch_to` →
`switch_to(prev, next)`, que vuelve
cuando `prev` corre otra vez sobre su propia pila de kernel.

## 4. Límites del subsistema

- Callers → solo `<ir0/sched.h>`.
- Una política no incluye ni llama a otra; ambas implementan `sched/core.h`.
- Sin `iretq` inline en código sched portable.

## 5. Relaciones

| Vecino | Interacción |
|--------|-------------|
| Process | `sched_add` / `sched_remove` |
| Syscalls | Bloqueo; wake desde idle poll |
| Timer | Quantum PIT; preemption al volver a userspace |
| Arch | First switch + ASM |

## 6. Hoja de ruta

- CFS fair real con ops propias.
- Preemption dentro del kernel (una syscall conserva la CPU hasta dormir).
- SMP — no implementado.
