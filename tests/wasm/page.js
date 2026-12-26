// SPDX-License-Identifier: GPL-3.0-only
// The smallest machine IR0 boots on in a browser, for scripts/wasm_run.py:
// a worker is the CPU, another its timer. What the console says is posted to
// the server in order, and then how the machine ended.
'use strict';

const WASM_PAGE = 65536;
// --max-memory of scripts/make/platform/wasm-link.mk, in pages.
const MAX_PAGES = 262144n;

let queue = [];
let sending = false;

async function send() {
	if (sending)
		return;
	sending = true;
	while (queue.length) {
		const batch = queue;
		queue = [];
		await fetch('/events', { method: 'POST', body: JSON.stringify(batch) });
	}
	sending = false;
}

function report(event) {
	const last = queue[queue.length - 1];

	if (event.console !== undefined && last && last.console !== undefined)
		last.console += event.console;
	else
		queue.push(event);
	send();
}

async function boot() {
	const config = await (await fetch('/config')).json();
	const module = await WebAssembly.compileStreaming(fetch('/kernel.wasm'));
	const disks = [];

	for (let i = 0; i < config.disks; i++)
		disks.push(await (await fetch(`/disk${i}`)).arrayBuffer());
	if (config.empty_disk_mib)
		disks.push(new ArrayBuffer(config.empty_disk_mib * 1024 * 1024));
	const memory = new WebAssembly.Memory({
		address: 'i64',
		initial: BigInt(config.mem_mib * 1024 * 1024 / WASM_PAGE),
		maximum: MAX_PAGES,
		shared: true,
	});
	const cpu = new Worker('cpu.js');
	const timer = new Worker('timer.js');
	// What performance.now() counts from differs between workers.
	const epoch = performance.timeOrigin;

	for (const w of [cpu, timer])
		w.onerror = (e) => report({ error: `${e.filename}:${e.lineno}: ${e.message}` });
	cpu.onmessage = ({ data }) => {
		if (data.shared !== undefined)
			timer.postMessage({ memory, shared: data.shared, epoch });
		else
			report(data);
	};
	timer.onmessage = () => cpu.postMessage({ start: true });
	cpu.postMessage({ module, memory, disks, epoch, cmdline: config.cmdline }, disks);
}

boot().catch((e) => report({ error: String(e.stack || e) }));
