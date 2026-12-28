# Shader preparation

A shader or pipeline WEMU has never compiled stops the picture while the host compiles it: about 0.1 s
each, a few seconds when a level loads. The library's **Prepare shaders** button compiles them before
playing.

## What is prepared

Two sources, in this order:

1. **The player's sessions.** While a game runs, the core notes a *recipe* of each shader and pipeline it
   compiles (`ShaderRecipes`): the guest microcode, the draw state its translation depended on and the
   fixed-function state of the pipeline.
2. **The game's own files.** `GameShaders` reads the content folder (and, for an update, that of the base
   game) and finds the programs compiled for the console: GFD blocks, `FSHA` shaders inside `BFRES`
   models, `BAHS` archives, inside any container and under any number of `Yaz0` layers. Their magic
   numbers and pointers are looked for, so no archive format has to be known. A game never played can be
   prepared.

No recipe is written by hand, there is no list for any game, and nothing is sent anywhere.

A program in a file does not tell how the game will draw with it. `expectedVertexShaders()` and
`expectedPixelShaders()` give the host shaders to expect:

| Unknown | What is done |
|---|---|
| Type of each texture | deduced from the sampling instructions of the microcode |
| Color targets | one shader writing every target the program was compiled for |
| sRGB, layers of an array, alpha function, depth bias | given by the draw, the shader is the same |
| Alpha test or not | both are compiled, the untested one first |
| 16-bit depth, texture borders the host cannot express, more than 16 textures | not foreseen: compiled during play, then noted |

Blending, formats and the like are not foreseen either: they belong to the pipeline, whose compilation is
much shorter once both shaders exist.

### Metal 4 pipelines (macOS 26, off by default)

With `WEMU_METAL4_PIPELINES=1`, `MetalPipelines` prepares the pipelines too. Metal 4 compiles a pair of
shaders once without the state of its color targets, then gives the pipeline of each blending, format and
mask in a millisecond or two. MoltenVK only knows the older calls, so the ones it makes are replaced: in a
preparation all of them go through Metal 4, and the pairs compiled are noted in `metal-*/pairs`; in a game
only those of the noted pairs do, and the others are compiled as usual. Every pair found in the files is
prepared. The variable must be set for both the preparation and the game.

The compiled code is not the same as for a pipeline made in one go: with 16-bit float targets and blending,
11 values out of 3.7 million differed by one unit in a test. No difference was found in the pictures of a
game.

### Order and threads

Preparing translates and compiles all this on several threads, without starting the game. It goes through
the code that draws use, so the files it leaves in the caches are the very ones a session looks for. What
is still missing is compiled during the game as before, and noted for next time.

Recipes hold no compiled code. After an update of WEMU, of the system or of the graphics driver they are
still valid, and the library shows that the game has to be prepared again.

## Files

In the private shader cache directory (`~/.cache/wemu/spirv`, or `WEMU_SHADER_CACHE_DIR`), named after
the path of the game's program:

| File | Content |
|---|---|
| `recipes-*.bin` | Append-only log of recipes, 1 to 2 MB per game. Each record is named by the hash of its content: a damaged one is skipped, a half-written end is cut. |
| `*.spv` | Translated shaders, compressed, shared by all games. Beyond 2 GB in all, a preparation deletes those used longest ago. |
| `metal-*/` | macOS only: what Metal compiled for this game (`MetalShaderCache`), at most 1.5 GB for each of its two files. Emptied after an update of macOS. |
| `metal-*/pairs` | With Metal 4 pipelines only: the pairs of shaders prepared, 8 bytes each. |
| `prepared-recipes-*.bin.txt` | Result of the last preparation, and the version of WEMU, system and driver it was made with. |

Metal normally keeps what it compiles in files of about 1 GB, shared by every program without a bundle:
two games prepared whole overflow them, and shaders vanish at random. `MTLSetShaderCachePath`, exported by
Metal but absent from its headers, gives each game its own. Without it, or with `WEMU_METAL_CACHE=0`, the
shared files are used.

A wrong or missing recipe costs a compilation during the game, never a wrong picture: nothing compiled is
read from these files.

## Command line

```
wemu --prepare-shaders <game.rpx>     # "progress <done> <total>" lines, then "result ..."
                                      # WEMU_CONTENT_LAYER=<folder>: content of the base game of an update
wemu --shader-states <game.rpx>...    # "<never|partial|ready|outdated> <known> <prepared> <failed> <bytes>"
```

SIGTERM or SIGINT stops the preparation once the pipelines being compiled are done; the next one resumes
from there. `WEMU_PREPARE_THREADS` sets the number of threads, three quarters of the machine's by default.

## Measurements

First launch of a game with an empty shader directory, M5 Pro, one run each, frames longer than 100 ms
over the whole session. `metal-*` is part of that directory: macOS knows none of the shaders either.

A game never played, prepared from its files alone:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 46 → 27 | 16.6 → 5.5 s | 5.5 → 2.4 s | 15 231 pipelines, 3 min 25 s, 1.0 GB |
| Breath of the Wild, lake | 72 → 29 | 28.9 → 8.5 s | 2.2 → 1.4 s | 18 390 pipelines, 6 min 54 s, 2.3 GB |

The same with `WEMU_METAL4_PIPELINES=1`:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 46 → 4 | 16.6 → 0.9 s | 5.5 → 0.5 s | 17 213 pipelines, 3 min 25 s, 1.0 GB |
| Breath of the Wild, lake | 72 → 25 | 28.9 → 5.9 s | 2.2 → 1.3 s | 29 937 pipelines, 7 min 44 s, 2.4 GB |

A session where nothing is left to compile still loses 0.5 s (Mario Kart 8) and 0.4 s (Breath of the Wild).

What is left without Metal 4 are the pipelines of states the files do not tell, and with or without it the
few shaders not foreseen.
Preparing a second time takes a few seconds.

With the recipes of one earlier session of the same scene, the best case:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 50 → 3 | 18.8 → 1.0 s | 5.9 → 0.7 s | 513 pipelines, 9.6 s, 69 MB |
| Breath of the Wild, lake | 63 → 13 | 23.7 → 3.6 s | 1.8 → 0.4 s | 605 pipelines, 11.0 s, 72 MB |
