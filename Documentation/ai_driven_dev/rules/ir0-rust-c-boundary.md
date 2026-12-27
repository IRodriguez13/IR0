<!-- IR0 AI dev rule: ir0-rust-c-boundary -->
<!-- alwaysApply: true -->
<!-- description: IR0 — Rust wraps public C APIs as black boxes and does not reimplement them -->

# IR0 — frontera Rust / C

El kernel es C y Rust. Rust entra por subsistema y **llama** las APIs
públicas de C. No las reescribe.

## Qué va en Rust

Decisión del maintainer (2026-12-21):

- Un subsistema va en Rust, sea del core o un driver, cuando se beneficia del
  modelo del lenguaje: vida y dueño de los objetos, límites de buffers,
  estado compartido, datos ajenos (disco, red, bus).
- No hay reescrituras masivas: lo que funciona en C se queda en C mientras
  los objetivos de la carrera no lo pidan. Lo nuevo y lo que se rehace por
  otro motivo es el momento de elegir.
- El commit dice qué clase de error evita. Pasar código a Rust sin eso no es
  un motivo.

Complementa `ir0-api-public-private.md` y `ir0-source-layout.md`.

## Capas (como Linux `rust/`)

| Capa | Dónde | Quién la usa |
|------|--------|----------------|
| Bindings | `rust/bindings/` | Solo `rust/kernel/`. Un driver no los importa. |
| Helpers | `rust/helpers/` | C mínimo para macros (`kfree`) y `static inline` que bindgen no exporta. |
| Abstracciones | `rust/kernel/` | Única API que usan los `.rs` de `drivers/`, `fs/` y el resto. |
| Driver | `drivers/<subsys>/*.rs` | Lógica del subsistema. Exporta los mismos símbolos C que el `.c` que reemplaza. |

## Caja negra

- Una llamada a C, hecha a través de la abstracción, es una caja negra.
  El código Rust **confía** en el valor de retorno y en los buffers que el
  header público documenta. No revalida la lógica interna de C ni duplica
  el algoritmo de esa función.
- Rust no reimplementa una API pública (`includes/ir0/*.h`,
  `includes/ir0/partition.h`, `includes/ir0/usb_host.h`,
  `includes/ir0/bluetooth.h`). La envuelve.
- `unsafe` vive solo en `rust/kernel/` y `rust/bindings/`, con el
  invariante escrito al lado de cada bloque.
- `rust/kernel/` no ofrece una función segura que tome o devuelva un puntero
  crudo: quien la llama no podría probar que es válido. Los drivers se
  compilan con `unsafe` denegado.
- Los `.rs` de un subsistema no declaran `extern "C"` propio y no hacen
  `use` de `rust/bindings`.
- Si Rust necesita algo que todavía no es API pública, primero se agrega
  la fachada C en `includes/ir0/` y después el wrapper. Rust no incluye
  `asm/` ni llama port I/O.

## APIs estables

Las firmas y la semántica de las fachadas públicas no cambian para
acomodar a Rust. `fs/`, `drivers/block/` y el arranque siguen llamando los mismos
símbolos C. El `.rs` los exporta con las macros de `rust/kernel/export.rs`.

## Qué usar

| Necesidad | Abstracción |
|-----------|-------------|
| Estado compartido (`static`) | `sync::Mutex<T>`: el dato solo se alcanza con el guard. No hay `static mut` ni celdas sin lock: el kernel es SMP. |
| Función que llama C | `c_fn!`; con un buffer: `c_show!` (texto), `c_read!` (bytes), `c_store!` (entrada). |
| Errores | `errno::Result` y `?`; el número negativo aparece solo al volver a C. |
| Texto para C | `text::Text` con `write!`: corta al tamaño del buffer y termina en NUL. |
| Registros de un dispositivo | `mmio::Regs`: cada acceso se verifica contra el mapeo; un offset que da el dispositivo pasa por `sub()`. |
| Memoria que usa un dispositivo | `dma::DmaBuf`: alineada, contigua, con límites, y se libera sola. El dispositivo tiene que estar detenido antes. |
| Esperar | `clock::sleep_ms()` dentro de un plazo. Nada de vueltas sin dormir. |

Lo que llega del disco, del bus o del aire es dato ajeno: se valida antes de
usarlo como índice, tamaño u offset.

## Punto flotante

El código del kernel no usa registros de punto flotante: solo se guardan al
cambiar de tarea, así que tocarlos corrompe al proceso. En C lo asegura
`-mno-sse` / `-mgeneral-regs-only`; en Rust, el ABI `softfloat` de
`rust/*.json`. `scripts/rust_kernel_build.sh` desensambla el archivo y falla
si aparece alguno.

## Pruebas

`tests/host/rust_drivers.c` enlaza el mismo `libir0_kernel.a` del kernel con
dispositivos simulados, que responden bien, mal o no responden. Un driver
nuevo agrega ahí el suyo. Corre en `make test-fast`.

## Anti-patrones

- Un driver Rust que declara `extern "C" { fn kmalloc ... }`.
- Reimplementar `ir0_block_read` o `copy_to_user` en Rust.
- Dos implementaciones, una C y otra Rust, del mismo símbolo.
- `asm!` o `core::arch` fuera de `arch/`.
