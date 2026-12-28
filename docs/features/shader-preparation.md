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
   prepared. The files also tell which vertex and pixel programs go together; those of particle effects
   (`EFTB`, a library of the SDK) are named by each emitter.

No recipe is written by hand, there is no list for any game, and nothing is sent anywhere.

A program in a file does not tell how the game will draw with it. `expectedVertexShaders()` and
`expectedPixelShaders()` give the host shaders to expect:

| Unknown | What is done |
|---|---|
| Type of each texture | deduced from the sampling instructions of the microcode |
| Color targets | one shader writing every target the program was compiled for |
| sRGB, layers of an array, alpha function, depth bias | given by the draw, the shader is the same |
| Alpha test or not | both are compiled, the untested one first |
| Several instances | a second vertex shader, for the programs that read the instance |
| Texture borders the host cannot express, more than 16 textures | not foreseen: compiled during play, then noted |

Blending, formats and the like are not foreseen either: they belong to the pipeline, whose compilation is
much shorter once both shaders exist.

### Metal 4 pipelines (macOS 26, Apple silicon)

With `WEMU_METAL4_PIPELINES=1`, which the application sets on Apple silicon unless it is started with
`WEMU_METAL4_PIPELINES=0`, `MetalPipelines` prepares the pipelines too. Metal 4 compiles a pair of
shaders once without the state of its color targets, then gives the pipeline of each number of targets,
blending, format and mask in less than a millisecond, seven at worst. MoltenVK only knows the older calls,
so the ones it makes are replaced, in a preparation and in a game prepared this way. With the core alone, the
variable must be set for both.

Every pair found in the files is prepared. Draws that only write depth, those of shadow maps above all, make
pairs of their own, because MoltenVK writes other shaders for them: every vertex program goes with the empty
pixel shader most of these draws use, and with the short programs that may cut holes in what they draw.

The compiled pairs are kept in archives of 1024, `metal-*/pairs-<n>.archive`, and `metal-*/pairs` tells which
archive has each one. Metal would keep them itself, but its files stop at 1 GB and then take nothing more,
without a word: Breath of the Wild needs four times that. An archive also holds the code it was made from,
for other GPUs; that quarter is cut off. Opening one takes 30 to 70 ms, so all are opened in the background
when the game starts. Reading a pair then takes half a millisecond.

An archive holds the code of each shader apart. A shader already in one is not compiled again for another
pair, whether by the preparation or by the game when it meets a pair that was not foreseen; only a vertex
shader is, for pixel shaders that read other outputs of it.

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
| `metal-*/` | macOS only: what Metal compiled for this game (`MetalShaderCache`). Each of its two files stops at 1 GB. Emptied after an update of macOS. |
| `metal-*/pairs`, `metal-*/pairs-*.archive` | With Metal 4 pipelines only: the pairs of shaders prepared, 16 bytes each, and their code, about 0.1 MB each. |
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
from there. `WEMU_PREPARE_THREADS` sets the number of threads: three quarters of the machine's by default, and
three times that with Metal 4, whose compiler does the work in another process at low priority. Threads take
turns to add to an archive, so eight are filled at once.

Two threads that compile the same shader at once make Metal crash now and then: both add it to the archive,
and the code of the first one is freed even if a third thread is reading it. So `MetalPipelines` never compiles
two pairs of the same vertex shader at once in an archive: the second one goes to another of the eight. Knowing
that the vertex shader is already there is not enough, because its code depends on which of its outputs the
pixel shader really uses, and only Metal knows that. If the driver crashes all the same, the pairs not in an
archive yet are lost, 8192 at most, and the application starts the core again as long as each try gets further
than the last one.

A copy of the directory works as well as the original, but for the libraries of `metal-*/`: macOS only reads
them again when the path of the copy has the same length. Otherwise each shader costs about 60 ms once more.

## Measurements

First launch of a game with an empty shader directory, M5 Pro, one run each, frames longer than 100 ms
over the whole session. `metal-*` is part of that directory: macOS knows none of the shaders either.

A game never played, prepared from its files alone:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 46 → 27 | 16.6 → 5.5 s | 5.5 → 2.4 s | 15 231 pipelines, 3 min 25 s, 1.0 GB |
| Breath of the Wild, lake | 72 → 29 | 28.9 → 8.5 s | 2.2 → 1.4 s | 18 390 pipelines, 6 min 54 s, 2.3 GB |

The same with `WEMU_METAL4_PIPELINES=1`, every pair prepared:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 46 → 3 | 16.6 → 1.2 s | 5.5 → 0.6 s | 39 947 pipelines, 4 min 15 s, 2.4 GB |
| Breath of the Wild, lake | 72 → 5 | 28.9 → 2.6 s | 2.2 → 1.7 s | 49 212 pipelines, 10 min 05 s, 6.6 GB |
| Breath of the Wild, village | 11 | 3.5 s | 1.7 s | the same |
| Breath of the Wild, rain | 10 | 3.4 s | 1.7 s | the same |

The village and the rain were not measured with an empty directory. The worst frame of Breath of the Wild comes
once, while the title screen loads: five pairs that were not foreseen, 1.5 s each, compiled together. A sixth one
costs 0.46 s during play. They are the same in every scene.

A session where nothing is left to compile still loses 0.5 s (Mario Kart 8) and 0.4 s (Breath of the Wild).

What is left without Metal 4 are the pipelines of states the files do not tell, and with or without it the
few shaders not foreseen.
Preparing a second time takes a few seconds.

With the recipes of one earlier session of the same scene, the best case:

| Scene | Frames > 100 ms | Time lost | Worst frame | Preparation |
|---|---|---|---|---|
| Mario Kart 8, race driven | 50 → 3 | 18.8 → 1.0 s | 5.9 → 0.7 s | 513 pipelines, 9.6 s, 69 MB |
| Breath of the Wild, lake | 63 → 13 | 23.7 → 3.6 s | 1.8 → 0.4 s | 605 pipelines, 11.0 s, 72 MB |
