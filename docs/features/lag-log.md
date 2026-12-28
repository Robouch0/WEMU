# Lag log

A lag met in a real session is hard to reproduce. The core notes each one as it happens, with what the
emulator was doing meanwhile, in one text file per game: `lags-<number>.txt`, in the private shader cache
directory (`~/.cache/wemu/spirv`, or `WEMU_SHADER_CACHE_DIR`). The most recent file is that of the last
game played. It never leaves the machine.

```
=== 2026-12-28 17:09  The Legend of Zelda Breath of the Wild [Update] [0005000e101c9500]
17:09:04     18.7 s  picture   1291     95 ms instead of 25 | pipelines 69 ms (2), waiting for a pipeline 67 ms, game waiting for the drawing 79 ms | 5 late so far, 0.4 s lost
               68 ms  pipeline: vertex 6dc4986632fe841f pixel c598d58acb421d13, format 0, mask 0, depth 1
```

A picture is late when it takes 1.5 times the median of the 64 before it, and at least 12 ms more. The
time of each kind of work is the time during which some of it was under way, on any thread: kinds overlap
and do not add up.

| In the file | Meaning |
|---|---|
| shaders | translated during play: not foreseen by the preparation |
| pipelines | compiled by the driver |
| waiting for a pipeline | drawing stopped until one was compiled: this makes the lag |
| waiting for the GPU | the GPU had not finished |
| game waiting for the drawing | the picture was too long to draw |
| drawing waiting for the game | the game itself was late: loading, or heavy computation |
| files | read by the game |
| recompiler emptied | its code buffer was full |

Under it come the longest shaders and pipelines, named as in `recipes-*.bin`.

A pause is not counted. When a game goes from 60 to 30 pictures a second, those of the first second are
noted too. Beyond 1 MB, the next session starts a new file and keeps the old one as `.old`.
`WEMU_LAG_LOG=0` turns the log off.

The cost is two clock reads for each kind of work above, and nothing is written while the game runs
smoothly. The code is in `core/src/utils/LagLog.cpp`.
