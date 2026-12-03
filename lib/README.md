# Generic kernel libraries

ISA-neutral helpers linked by the kernel live here. Public contracts are
declared by headers under `includes/`; architecture code must consume those
contracts instead of adding private copies.

- `string.c`: bounded memory/string primitives, integer conversion, and the
  kernel `snprintf`/`vsnprintf` formatter.
- `strerror.c`: the canonical errno-to-message table from `<errno.h>`.

Implementations stay freestanding, portable across supported ISAs, and free
of firmware or scheduler dependencies. Host tests compile these same sources
through `tests/host/` so test and kernel builds cannot silently diverge.
