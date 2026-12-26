// SPDX-License-Identifier: GPL-3.0-only
// The timer of one CPU: its thread cannot be interrupted, so this one sleeps
// to the deadline that struct wasm_cpu_shared (arch/wasm/host.h) holds.
'use strict';

const ANY = 0, TICK = 1, CHANGE = 3;	/* int32_t */
const DEADLINE = 2;			/* int64_t */

onmessage = ({ data: { memory, shared, epoch } }) => {
	const words = new Int32Array(memory.buffer, Number(shared), 6);
	const longs = new BigInt64Array(memory.buffer, Number(shared), 3);

	postMessage({ ready: true });
	for (;;) {
		const change = Atomics.load(words, CHANGE);
		const deadline = Atomics.load(longs, DEADLINE);
		const left = deadline ? Number(deadline) / 1e6 -
			(performance.timeOrigin - epoch + performance.now()) : Infinity;

		if (left > 0) {
			Atomics.wait(words, CHANGE, change, left);
			continue;
		}
		// One shot: not again until the CPU asks, unless it already has.
		if (Atomics.compareExchange(longs, DEADLINE, deadline, 0n) !== deadline)
			continue;
		Atomics.store(words, TICK, 1);
		Atomics.store(words, ANY, 1);
		Atomics.notify(words, ANY);
	}
};
