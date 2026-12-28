# IR0 Kernel Manager (kmang)

| Campo | Valor |
|-------|-------|
| Estado | Herramienta host independiente; no es un target del Makefile raíz |
| Fuente | `scripts/kernel_manager.py` |
| Tests | `tests/host/test_kernel_manager.py` |
| Alcance | Catálogo de ISO de kernel para máquinas persistentes |

`kernel_manager.py` queda disponible para experimentos con máquinas
persistentes que ya tengan un catálogo bajo `IR0-machines/`. El Makefile
actual, que sólo construye el kernel, no ofrece `make kmang`, `make poweron` ni
`make kernel-manager-*`. El flujo soportado usa `make run DISK=…`.

## CLI

Cada invocación necesita un directorio de máquina y funciona sin terminal:

```sh
python3 scripts/kernel_manager.py --machine-dir IR0-machines/x86_64/desktop/default \
  --arch x86_64 list
python3 scripts/kernel_manager.py --machine-dir … --arch x86_64 \
  --source kernel-x64-userspace.iso --version 0.0.1-rc5 compare
python3 scripts/kernel_manager.py --machine-dir … --arch x86_64 help
```

Los subcomandos son `install`, `install-workspace`, `select`, `delete`,
`prune`, `list`, `info`, `verify`, `resolve`, `workspace`, `compare`, `help`
y `tui`. `compare` devuelve estado 1 cuando el workspace difiere de Default:
es una señal de drift esperada. Entrada inválida o fallos del catálogo devuelven
estado 2.

## Contrato de la TUI

Ejecutá el mismo comando con el subcomando `tui` desde una terminal
interactiva. La leyenda inferior y `h`, `?` o F1 muestran siempre las teclas:

| Tecla | Acción |
|-------|--------|
| ↑/↓, PgUp/PgDn | Mover o paginar la selección |
| `i` | Registrar el ISO del workspace y seleccionarlo como Default |
| `r` | Reconstruir el ISO, registrarlo y seleccionarlo |
| Enter | Seleccionar la entrada resaltada |
| `b` | Verificar Default/Fallback y salir con el resultado de boot |
| `c` | Comparar bytes e identidad del workspace con Default |
| `s` | Mostrar metadatos y procedencia |
| `v` | Verificar y registrar metadatos |
| `d` | Borrar una entrada que no sea Default/Fallback (dos veces) |
| `p` | Purgar todo salvo Default y Fallback (dos veces) |
| `h`, `?`, F1 | Ayuda desplazable |
| `q`, Esc | Salir sin seleccionar ni arrancar |

La TUI nunca sustituye silenciosamente una imagen. `Default` es el symlink
`kernel-current.iso` y `Fallback` es el Default anterior. `resolve` verifica
primero Default y después Fallback; si ambos están corruptos falla en claro.

## Identidad y seguridad

Una entrada se llama `{IR0_VERSION_STRING}-build{N}`. `N` proviene del símbolo
ELF embebido `ir0_build_number` y es local al `.build_number` del host; no es un
identificador global. Al registrar, la herramienta comprueba payload extraíble,
arquitectura ELF, build/release embebidos, SHA-256 y metadatos.

También rechaza traversal de rutas, discrepancias de build o arquitectura y
colisiones del mismo id con bytes distintos. Un `flock` por máquina impide dos
escritores simultáneos.

## Relación con el build activo

`make run` no consulta este catálogo. El Makefile activo construye y ejecuta el
artefacto elegido por `ARCH`/`BOARD`; ISD se adjunta desde su repositorio
hermano mediante `DISK=…`. kmang no reemplaza la gestión de paquetes de ISD ni
los tests KTM dentro del guest.

## Verificación

```sh
python3 tests/host/test_kernel_manager.py
make test-fast
make arch-guard
```

Los tests host crean catálogos temporales y no modifican `IR0-machines/`.
