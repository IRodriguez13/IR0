<!-- IR0 AI dev rule: ir0-rust-c-boundary -->
<!-- alwaysApply: true -->
<!-- description: IR0 — Rust wraps public C APIs as black boxes and does not reimplement them -->

# IR0 — frontera Rust / C

El kernel sigue siendo C en el núcleo. Rust entra en piezas concretas
(USB, Bluetooth, parseo de particiones) y **llama** las APIs públicas de C.
No las reescribe.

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
- Los `.rs` de un subsistema no declaran `extern "C"` propio y no hacen
  `use` de `rust/bindings`.
- Si Rust necesita algo que todavía no es API pública, primero se agrega
  la fachada C en `includes/ir0/` y después el wrapper. Rust no incluye
  `asm/` ni llama port I/O.

## APIs estables

Las firmas y la semántica de las fachadas públicas no cambian para
acomodar a Rust. `fs/`, `block/` y el arranque siguen llamando los mismos
símbolos C. El `.rs` los exporta con `#[no_mangle] extern "C"`.

## Anti-patrones

- Un driver Rust que declara `extern "C" { fn kmalloc ... }`.
- Reimplementar `ir0_block_read` o `copy_to_user` en Rust.
- Dos implementaciones, una C y otra Rust, del mismo símbolo.
- `asm!` o `core::arch` fuera de `arch/`.
