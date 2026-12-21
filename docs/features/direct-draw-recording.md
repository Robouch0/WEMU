# Recording direct draws on a second thread

Replay is the critical path once a title draws heavily: a four-player Mario Kart 8
race submits about 1,700 draws per frame, and the replay thread spent roughly a
quarter of its time recording Vulkan commands for them. Direct draws are now
recorded on their own thread (`wemu-record`) while the replay thread prepares the
next draws.

## How a draw is split

`VulkanRasterBackend::renderImpl` still validates and prepares every draw on the
replay thread, so rejections (software fallback) and residency decisions stay
synchronous. For a direct draw it then builds a `QueuedDraw`:

- `DirectRenderer::prepare` runs immediately. It picks the color and depth images
  (rendering in place or taking one from the target pool), bumps their versions,
  snapshots row padding and returns the readback tickets. Later draws see these
  versions right away, exactly as before.
- `DirectRenderer::record` runs on the record thread, in queue order: texture
  classification and uploads, descriptors, pipelines, render passes and every
  `vkCmd*` call.

A queued draw owns what recording reads after `renderImpl` returns. Owners that
keep borrowed bytes alive and immutable are retained (snapshot owners, readback
tickets, vertex array owners); other bytes (CPU target, depth and stencil uploads,
uncached vertices, private textures) are copied. Shared textures are never
copied: their cache key includes the snapshot address. Draws are handed to the
record thread eight at a time (each handover takes the queue's lock), and recorded
draws are recycled on the replay thread that allocated their buffers.

## Synchronization

The replay thread drains the queue before anything else reads or submits backend
state: readbacks (`DirectRenderer::read`), stream output, bundle draws and the
statistics getters. `Context` submission state and the format-properties cache
are locked; a fence is awaited without the lock. A recording failure is rethrown
on the replay thread at the next push or drain. `WEMU_NATIVE_RECORD_THREAD=0`
records inline, for comparison and debugging.

## Presenting after the next frame is handed off

`GX2SwapScanBuffers` used to present the previous frame before handing the new
one to the replay thread, leaving it idle while the frame was sent to the window.
The finished TV and GamePad images are now swapped out of the replayer, the new
frame is submitted, and the previous one is presented while it replays.
Presentation still trails the guest by one frame.

## Measurements

Mario Kart Stadium Grand Prix race, presents 4600–5200 (4P) or 4000–4600 (1P),
Release build, i7-14650HX and RTX 4070 Laptop on AC power. Interleaved runs of the
same build were compared, because a warm laptop shifts absolute numbers.

| Change | 4 players | 1 player |
| --- | ---: | ---: |
| Inline recording → record thread | 34.4 → 38.4 fps | 41.3 → 46.5 fps |
| Present before → after hand-off | 38.4 → 42.1 fps | 37.9 → 42.1 fps |

Captured frames are pixel-identical with and without the record thread in Mario
Kart 8 (one and four players), Super Smash Bros. (four fighters) and Pikmin 3.
`scratchpad/mk8_bench.sh` reproduces the race (see
[local multiplayer](../design/local-multiplayer.md)).

## Diagnosing slow scenes in the desktop app

Run the same input sequence and camera twice with the same build and shader
cache state. A desktop session configured with `QT_WEMU_SESSION_PROBE` accepts
two optional environment variables.

- `QT_WEMU_FRAME_PROFILE=1` writes CPU and replay stage times to the core log.
  Compare `FRAME_PROFILE` and `REPLAY_PROFILE` separately. The threads overlap.
- `QT_WEMU_RASTER_PROFILE_FROM=N` enables per-draw timings and shader diagnostics
  starting at frame N. Keep this interval short. Look for repeated
  `NATIVERASTER` rejections and inspect the associated `RASTER_STAGES` records.

Disable both options for frame-rate comparisons. Use consecutive
`presented_seconds` values from the same sequence interval in `frames.csv`.
Report frame time percentiles alongside average FPS. Check screenshots to
exclude runs where the input sequence selected a different scene.

Direct draws validate up to 32 textures. The recording thread uses this
bound for temporary descriptors and barriers. Its cached pipeline pointer is
valid while the context owns the map entry. Drain all queued recording work
before invalidating that cache. The texture budget counts the native format
of each rendered layer and mip level, including depth and half-float images.
