# Shader preparation

A shader or pipeline WEMU has never compiled stops the picture while the host compiles it: about 0.1 s
each, a few seconds when a level loads. The library's **Prepare shaders** button compiles them before
playing.

## What is prepared

While a game runs, the core notes a *recipe* of each shader and pipeline it compiles
(`ShaderRecipes`): the guest microcode, the draw state its translation depended on and the fixed-function
state of the pipeline. No recipe is written by hand, and none is shared or sent anywhere: they describe
what this machine's own sessions met.

Preparing a game translates and compiles its recipes again, on several threads, without starting the
game. It goes through the code that draws use, so the files it leaves in the caches are the very ones a
session looks for. A place never visited may still need shaders nobody met: they are compiled during the
game as before, and noted for next time.

Recipes hold no compiled code. After an update of WEMU, of the system or of the graphics driver they are
still valid, and the library shows that the game has to be prepared again.

## Files

In the private shader cache directory (`~/.cache/wemu/spirv`, or `WEMU_SHADER_CACHE_DIR`), named after
the path of the game's program:

| File | Content |
|---|---|
| `recipes-*.bin` | Append-only log of recipes, 1 to 2 MB per game. Each record is named by the hash of its content: a damaged one is skipped, a half-written end is cut. |
| `prepared-recipes-*.bin.txt` | Result of the last preparation, and the version of WEMU, system and driver it was made with. |

A wrong or missing recipe costs a compilation during the game, never a wrong picture: nothing compiled is
read from these files.

## Command line

```
wemu --prepare-shaders <game.rpx>     # "progress <done> <total>" lines, then "result ..."
wemu --shader-states <game.rpx>...    # "<never|partial|ready|outdated> <known> <prepared> <failed> <bytes>"
```

SIGTERM or SIGINT stops the preparation once the pipelines being compiled are done; the next one resumes
from there. `WEMU_PREPARE_THREADS` sets the number of threads, three quarters of the machine's by default.

## Measurements

First launch with shaders macOS has never seen, M5 Pro, one run each, frames longer than 100 ms over the
whole session:

| Scene | Without | Prepared | Time lost | Worst frame | Preparation |
|---|---|---|---|---|---|
| Mario Kart 8, race driven | 50 | 3 | 18.8 → 1.0 s | 5.9 → 0.7 s | 513 pipelines, 9.6 s, 69 MB |
| Breath of the Wild, lake | 63 | 13 | 23.7 → 3.6 s | 1.8 → 0.4 s | 605 pipelines, 11.0 s, 72 MB |

The recipes came from one earlier session of the same scene, the best case.
