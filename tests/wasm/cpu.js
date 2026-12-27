// SPDX-License-Identifier: GPL-3.0-only
// One CPU of the machine: the imports that arch/wasm/host.h declares.
'use strict';

importScripts('jit.js');

const EIO = 5;

let ex;			/* the exports of the kernel */
let bytes, words;	/* its memory */
let disks, epoch, cmdline;
let taskStart, userLoop;
let over = false;
/*
 * By address of the task: its shadow stack pointer, and what resumes it. A
 * dead one stays until its address is of another.
 */
const tasks = new Map();
/*
 * Thrown through a stack that nobody goes back to, so that the engine has it
 * again at once: left suspended, some thousands of them stop the machine.
 */
const DROPPED = new Error('a dropped kernel stack');

function fail(e) {
	if (over || e === DROPPED)
		return;
	over = true;
	postMessage({ error: String(e.stack || e) });
}

/* Not from inside the import: that would nest a stack in another's. */
function begin(entry, sp, arg) {
	queueMicrotask(() => {
		ex.__stack_pointer.value = sp;
		entry(arg).then(() => fail(new Error('a kernel stack returned')), fail);
	});
}

function hostSwitch(prev, next, sp) {
	const from = { sp: ex.__stack_pointer.value };
	const stopped = new Promise((resolve, reject) => {
		from.resume = resolve;
		from.drop = reject;
	});

	/* 0 is the boot stack, that nobody goes back to. */
	if (prev)
		tasks.set(prev, from);
	if (sp) {
		tasks.get(next)?.drop(DROPPED);
		tasks.delete(next);
		begin(taskStart, sp, prev);
	} else {
		const to = tasks.get(next);

		if (!to)
			throw new Error(`switch to a task that never ran: ${next.toString(16)}`);
		tasks.delete(next);
		to.resume(prev);
	}
	return stopped.then((last) => {
		ex.__stack_pointer.value = from.sp;
		return last;
	});
}

function hostUser(task, sp) {
	begin(userLoop, sp);
	throw DROPPED;
}

function clockNs() {
	return BigInt(Math.floor((performance.timeOrigin - epoch + performance.now()) * 1e6));
}

/* What takes no shared memory gets a copy. */
function copyOut(at, len) {
	return bytes.slice(Number(at), Number(at) + Number(len));
}

function diskRange(disk, offset, len) {
	const image = disks[disk];
	const start = Number(offset);

	return image && start + Number(len) <= image.length ?
		image.subarray(start, start + Number(len)) : null;
}

const decoder = new TextDecoder('utf-8', { fatal: false });

const imports = {
	switch: new WebAssembly.Suspending(hostSwitch),
	user: hostUser,
	clock_ns: clockNs,
	realtime_ns: () => BigInt(Date.now()) * 1000000n,
	wait: (any) => { Atomics.wait(words, Number(any) / 4, 0); },
	timer_kick: (change) => { Atomics.notify(words, Number(change) / 4); },
	cmdline: (buf, size) => {
		const text = new TextEncoder().encode(cmdline).subarray(0, Number(size) - 1);

		bytes.set(text, Number(buf));
		bytes[Number(buf) + text.length] = 0;
		return BigInt(text.length);
	},
	random: (buf, len) => {
		for (let at = 0; at < Number(len); at += 65536)
			bytes.set(crypto.getRandomValues(new Uint8Array(
				Math.min(65536, Number(len) - at))), Number(buf) + at);
	},
	console_write: (buf, len) => {
		postMessage({ console: decoder.decode(copyOut(buf, len), { stream: true }) });
	},
	console_read: () => -1,
	input_read: () => -1n,
	cpu_count: () => 1,
	cpu_self: () => 0,
	cpu_start: () => -1,
	disk_size: (disk) => BigInt(disks[disk] ? disks[disk].length : 0),
	disk_read: (disk, offset, buf, len) => {
		const from = diskRange(disk, offset, len);

		if (!from)
			return -EIO;
		bytes.set(from, Number(buf));
		return 0;
	},
	/* Kept in this worker: the image of the server is never written. */
	disk_write: (disk, offset, buf, len) => {
		const to = diskRange(disk, offset, len);

		if (!to)
			return -EIO;
		to.set(copyOut(buf, len));
		return 0;
	},
	disk_flush: () => 0,
	share_present: () => 0,
	p9_exchange: () => -19,
	net_present: () => 0,
	net_mac: () => {},
	net_send: () => -19,
	net_recv: () => 0,
	exit: (status) => {
		over = true;
		postMessage({ exit: status });
		throw new Error('the machine is off');
	},
};

async function prepare(data) {
	({ epoch, cmdline } = data);
	disks = data.disks.map((d) => new Uint8Array(d));
	bytes = new Uint8Array(data.memory.buffer);
	words = new Int32Array(data.memory.buffer);
	const instance = await WebAssembly.instantiate(data.module,
		{ env: { memory: data.memory }, ir0: imports,
		  unkernel: jitImports(data.memory, () => ex) });

	ex = instance.exports;
	taskStart = WebAssembly.promising(ex.ir0_task_start);
	userLoop = WebAssembly.promising(ex.ir0_user_loop);
	postMessage({ shared: ex.ir0_cpu_shared(0) });
}

onmessage = ({ data }) => {
	if (data.start)
		WebAssembly.promising(ex.ir0_start)().catch(fail);
	else
		prepare(data).catch(fail);
};
