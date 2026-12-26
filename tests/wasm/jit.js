// SPDX-License-Identifier: GPL-3.0-only
// The host's side of kwemu's JIT: the imports of the module "unkernel", that
// a kernel has when its emulator was built with it (kw_emu.h, last comment).
// kwemu writes a small module for each piece of code that is run often; its
// function takes the place of a stub in the kernel's table of functions.
// A kernel without the JIT does not import them.
'use strict';

const JIT_AVAILABLE = 1 << 0;
const JIT_SHARED_MEMORY = 1 << 3;
const JIT_TABLE = 1 << 4;
const JIT_SIMD = 1 << 5;
const JIT_TAIL_CALLS = 1 << 7;
const JIT_CHAINING = 1 << 9;
/* The function returns at once when it is called with no CPU. */
const COMPILE_WARM = 1 << 0;

/* exports() is what the kernel exports, once there is one. */
function jitImports(memory, exports) {
	const stubs = new Map();
	const table = () => exports().__indirect_function_table;

	return {
		/* No fused multiply-adds nor the JIT's second module format: neither
		   is needed, and v2 was not tried here. */
		kw_host_jit_caps: () => JIT_AVAILABLE | JIT_SHARED_MEMORY | JIT_TABLE |
			JIT_SIMD | JIT_TAIL_CALLS | JIT_CHAINING,
		kw_host_jit_compile: (at, len, slot, flags) => {
			const index = BigInt(slot);

			try {
				const code = new Uint8Array(memory.buffer, Number(at), Number(len)).slice();
				const { f } = new WebAssembly.Instance(new WebAssembly.Module(code),
					{ env: { memory, table: table() } }).exports;

				/* The engine compiles it now, not at its first use. */
				if (flags & COMPILE_WARM)
					f(0n, 0n, 0n, 0n);
				if (!stubs.has(slot))
					stubs.set(slot, table().get(index));
				table().set(index, f);
				return 0;
			} catch (e) {
				console.error(`jit: ${e}`);
				return -1;	/* it goes on interpreting this one */
			}
		},
		kw_host_jit_free: (slot) => {
			if (!stubs.has(slot))
				return;
			table().set(BigInt(slot), stubs.get(slot));
			stubs.delete(slot);
		},
	};
}
