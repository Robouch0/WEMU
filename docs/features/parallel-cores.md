# Emulated cores on several host threads

Each of the three Espresso cores gets a host thread when `WEMU_PARALLEL_CORES=1`. The desktop
application sets it on Apple Silicon Macs; `WEMU_PARALLEL_CORES=0 ./build/gui/appgui` goes back to one
host thread that runs the guest threads of the three cores in turn. On other hosts the application
only passes `WEMU_PARALLEL_CORES=1` on when asked. With it:

- the main core keeps the thread that created the window, which also handles window events, the
  pause, audio frames and alarms;
- the two others (`wemu-core0`, `wemu-core2`) start once the application's preinit is over;
- the diagnostics that observe every dispatch (`WEMU_WATCH_*` and the like) keep the single thread.

## What is shared

`GuestMachine` holds what the cores share: the loaded binary and its RAM, the scheduler, hooks,
controller state. An `Interpreter` is one core: registers, decoded blocks and compiled code.

Guest code runs without any lock. HLE calls, hooks and everything that uses the scheduler run inside
an `Interpreter::SharedScope`, which takes one lock (`GuestLock`), so they stay atomic towards each
other. Code that waits for the host inside an HLE call (end of the previous frame's replay, frame
pacing) opens an `Interpreter::WaitScope` so that the other cores go on meanwhile. References to
shared state must not be kept across one.

## Scheduling

- A core only runs the threads whose affinity allows it. `OSGetCoreId` returns the core that asks.
- A thread that waits always leaves its core. A core without a thread waits for a wake-up: it spins
  for 30 microseconds, then sleeps.
- Only a higher priority takes a core from a running thread. This, a suspension or an affinity change
  made by another core apply at the next service tick, at most 100000 instructions later.
- The cores share one clock, which follows the core that is furthest ahead. When every core waits, it
  jumps to the next timed wake-up, by a millisecond at most so that audio frames and alarms are due
  on time.

## Memory

- `lwarx` keeps the value it read and `stwcx.` stores with a host compare-and-exchange on it. Unlike
  the hardware, it succeeds when the word was changed and then changed back.
- `sync`, `isync`, `eieio` and `OSMemoryBarrier` become host barriers.
- `OSCompareAndSwapAtomic` and the other `OS...Atomic` calls are host atomics.
- A page is marked before its code is decoded, and the marks are never cleared, so a core notices
  code written by another one at its next block lookup outside compiled code.

## Results

M5 Pro, no frame limit, warm caches, one session each:

| Scene | one thread | one per core |
| --- | --- | --- |
| BotW, village, running (frames 1220-1460) | 23.8 FPS, median 41.3 ms | 24.9 FPS, median 38.2 ms |
| BotW, lake, running (frames 1220-1460) | median 32.4 ms | median 32.3 ms |
| MK8, driven (frames 2400-3600) | 119 FPS, median 7.2 ms | 143 FPS, median 6.0 ms |

In the village the main core then spends half of its time waiting for the replay thread, which is
95 % busy: the guest CPU no longer limits BotW, the replay does.

Also run to the end without an error: 13000 frames of MK8 (menu movie, race, three pauses) and 5000
frames of BotW from its introduction. Only run on macOS so far: the generic path is compiled, not run.
