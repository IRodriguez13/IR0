# TTY y consola de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.3 |
| Fase IR0 | T1–T2 |
| Estado | stable |
| Depende de | drivers, syscalls, devfs |
| Página man | IR0-tty (sección 7) |
| Fuentes principales | `includes/ir0/tty.h`, `drivers/tty/{tty_io,n_tty,tty_jobctrl,console,pty}.c`, `drivers/tty/vt/{keyboard,vt,vt_ioctl}.c` |

> **Última verificación:** 2026-12-16

## 1. Visión general

Una terminal es un `struct tty_struct`: su termios, tamaño de ventana, buffer de
entrada, sesión y grupo en primer plano, detrás de un solo lock. Hay nueve: la
consola y ocho esclavos de pseudo-terminal. Todas se leen, escriben, consultan y
controlan con un único `struct file_operations`, `tty_fops`, y una única
disciplina de línea, `n_tty.c`. Lo que cambia entre ellas es
`struct tty_operations`.

## 2. Archivos

| Archivo | Rol | Linux |
|---------|-----|-------|
| `drivers/tty/tty_io.c` | `tty_fops`, ioctls de termios y winsize, puertos serie | `tty_io.c`, `tty_ioctl.c` |
| `drivers/tty/n_tty.c` | Disciplina de línea: entrada canónica y raw, eco, ONLCR | `n_tty.c` |
| `drivers/tty/tty_jobctrl.c` | Terminal de control, grupo en primer plano, hangup | `tty_jobctrl.c` |
| `drivers/tty/console.c` | La terminal de consola y sus nodos | `vt/vt.c` (mitad tty) |
| `drivers/tty/pty.c` | `/dev/ptmx` y `/dev/pts/N` | `pty.c` |
| `drivers/tty/vt/vt_ioctl.c` | `VT_*` y `KD*` (console_ioctl(2)) | `vt/vt_ioctl.c` |
| `drivers/tty/vt/keyboard.c` | De eventos de teclas a bytes | `vt/keyboard.c` |

| Nodo | Dispositivo | Terminal |
|------|-------------|----------|
| `/dev/console` | 5,1 | la consola |
| `/dev/tty0`, `/dev/tty1` | 4,0 y 4,1 | la consola |
| `/dev/tty` | 5,0 | la terminal de control de quien abre, o `ENXIO` |
| `/dev/ptmx` | 5,2 | un master nuevo en cada open |
| `/dev/pts/0..7` | 136,N | el esclavo del master N, mientras esté abierto |
| `/dev/serial` | ninguno | solo IR0: salida serie cruda para marcas de prueba |

## 3. Flujo de datos

```text
  keyboard, serial RX, master write, TIOCSTI
        |
        v
  tty_receive_buf --> n_tty_receive_char: signals, echo, line editing
        |                                        | echo
        v                                        v
  ldata.read_buf (4096) --> read(2)      n_tty_output --> ops->write
                                                 ^
  write(2) --------------------------------------+
                console: console_backend (screen + serial mirror)
                pty:     ring of 4096 bytes --> master read(2)
```

## 4. Invariantes

1. `tty->lock` protege todos los campos de la terminal y, en una pty, los del
   par. Nunca se mantiene al enviar una señal, copiar memoria de usuario o
   dormir. Las funciones `n_tty_*` corren con él tomado.
2. `tty->write_lock` (un mutex) mantiene entero cada `write(2)`; se toma antes.
3. Un byte se consume o se rechaza, nunca se pierde en silencio, cuando quien
   escribe puede esperar: el write del master bloquea o devuelve `EAGAIN`
   mientras la entrada del esclavo está llena, y el del esclavo mientras lo está
   su salida.
4. En modo raw, `poll(2)` compara los bytes con VMIN cuando VTIME es 0.
5. Un número de pty queda libre solo cuando se cerraron el master y todos los
   open del esclavo. El nodo del esclavo existe desde el open del master hasta
   su close.
6. Cerrar un master cuelga al esclavo: read devuelve 0, write `EIO`, y el líder
   de sesión y el grupo en primer plano reciben SIGHUP y SIGCONT.
7. Un líder de sesión que termina devuelve su terminal, con SIGHUP y SIGCONT al
   grupo en primer plano. La consola vuelve además a su termios por defecto.

## 5. No implementado

SIGTTIN y SIGTTOU para grupos en segundo plano, VSUSP, VKILL y VWERASE, ECHOCTL,
TIOCNOTTY, TIOCPKT, y devpts como sistema de archivos propio (`/dev/pts` es
parte de devtmpfs, con ocho esclavos).

## 6. Consejos de depuración

- Conformidad: los casos `fd_pty_*` y `smp_pty_*` de `tests/conformance`, que
  también corren en un host Linux.
- Contrato de consola: `make ir0-selftest-tty-abi-x86` y `-arm64`.
- `python3 scripts/linux_abi_audit.py --contract pty_multiplex`.
- ash interactivo: `Documentation/esp/fase58e-ash-interactive-console.md`.
- Caracteres repetidos en una línea vienen del i8042, no del eco: ver IR0-input.
