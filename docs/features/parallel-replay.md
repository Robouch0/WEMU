# Replay on several threads

`WEMU_PARALLEL_REPLAY=1` lets the replay thread hand part of a frame to other host threads. It is off
by default everywhere, and the desktop application passes it on when asked:
`WEMU_PARALLEL_REPLAY=1 ./build/gui/appgui`.

It covers one kind of work so far: the stream-output passes that the CPU shades. BotW computes its
particles this way, 30 to 40 passes a frame through one large vertex shader, which the replay thread
otherwise interprets one vertex at a time while every later draw waits.

## How a pass leaves the replay thread

- `startStreamOut()` copies everything the pass reads: constants, attribute bytes, and the texels of
  the textures its program samples (`FrozenTexture`). A texture the GPU rendered is copied on the GPU
  and only waited for by the thread that samples it.
- The threads of `BackgroundWorkers` (a quarter of the host's, four at most) take the vertices of a
  `StreamOutPass` four at a time and write to buffers of its own, never to guest memory.
- `finishStreamOut()` runs on the replay thread: it shades what is left, waits for the others, then
  writes the records to guest memory. The passes finish in submission order.

## When its output is needed

A pass finishes before the first command that uses a byte it writes: attributes, indices, textures,
constants, another stream output, copies and clears. The other commands go on without waiting. Every
pass is finished by the end of its frame's replay, before the next frame's buffers are captured.

A pass stays on the replay thread when its program does something `StreamOutTraits` does not know,
when it writes over a texture it could read, or when an earlier run of the program failed in the
background (`[STREAMOUT] background pass` in the log, once).

They are also finished before the replay tells `GX2DrawDone` that the start of a frame is drawn, since
the title may read their records next.

## Checking it

`WEMU_STREAMOUT_VERIFY_EVERY=1` shades every pass on the replay thread as well and compares the bytes;
a difference stops the game. The title may already refill the attributes for its next frame while the
replay thread waits for the GPU, so both start from the bytes copied when the pass was submitted.
30761 passes matched: BotW in the village and in heavy rain (with one thread per emulated core), and a
driven MK8 race.

Do not compare images of two sessions without making sure they follow the same path: BotW takes one of
three in the village and one of two at the lake, whatever the version.

## Results

M5 Pro, no frame limit, warm caches, one thread per emulated core, one session each:

| Scene | off | on |
| --- | --- | --- |
| BotW, village, running (frames 1220-1460) | 31.2 FPS, median 32.0 ms | 32.3 FPS, median 30.6 ms |
| BotW, lake, running (frames 1220-1400) | 33.2 FPS, median 29.5 ms | 34.5 FPS, median 27.2 ms |
| MK8, driven (frames 2400-3600) | 146 FPS, median 6.2 ms | 157 FPS, median 5.9 ms |

A driven MK8 race differs from one session to the next: its line shows no loss, not a gain.

Images are identical to the pixel in the village and at the lake between sessions that follow the same
path. Only run on macOS so far.

Shading the particles took 17 % of the replay thread in the village and takes 4 % now, but the frame
only gains 1.4 ms: the rest of the replay is still one thread, busy 90 % of the time.
