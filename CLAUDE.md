# WEMU — règles pour le travail de performance

WEMU est un émulateur Wii U (Espresso PowerPC 750 tri-cœur, GPU Latte R7xx/GX2,
Cafe OS en HLE). Ces règles valent pour toute session d'optimisation.

## Branches

- `dev` : projet principal (Linux d'abord).
- `feat/macos-native-build` : branche longue durée pour le travail dédié macOS / Apple Silicon.
  On y merge `dev` régulièrement (`git merge dev`), jamais l'inverse sans
  décision explicite. Les optimisations spécifiques macOS se font ici.
- Une amélioration générique (toutes plateformes) faite sur `feat/macos-native-build` doit rester
  isolée dans son propre commit, pour pouvoir la cherry-pick vers `dev`.

## Build et lancement

- Release : `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel`
- Binaires : `./build/gui/appgui` (GUI), `./build/core/wemu` (cœur)
- Tests : `ctest --test-dir build --output-on-failure`
- Jeux : dossier `games/` (jamais commité).
- Variables utiles : `WEMU_ARM64_JIT=1` (recompilateur AArch64, activé par défaut
  par la GUI sur Apple Silicon), `WEMU_UNTHROTTLED=1` (sans limite de 60 Hz, pour
  mesurer), `WEMU_SHADER_CACHE_DIR=<dossier vide>` (session à froid).
- Fenêtre scriptée / capture : `scratchpad/session_probe.py`.

## Règle n°1 : pas de hacks spécifiques à un jeu

Toute optimisation est une amélioration générale de l'émulation (CPU/JIT, HLE,
pipeline GPU, mémoire, synchro). Interdit : patchs par title ID, raccourcis
valables pour un seul jeu, baisse de précision. Si ça change le rendu, le timing
ou l'audio, c'est un bug, pas une optimisation.

## Optimisations macOS / Apple Silicon

Autorisées : NEON, ARMv8.x (LSE, CRC32), recompilateur AArch64, MAP_JIT +
`pthread_jit_write_protect_np`, pages de 16 Ko, mémoire unifiée
(MTLStorageModeShared), QoS des threads, `os_unfair_lock`.

Conditions :
- Isolation par `#if defined(__APPLE__) && defined(__aarch64__)`, ou fichiers
  séparés ajoutés seulement côté macOS dans CMake. Préférer une interface
  commune avec deux implémentations aux `#ifdef` dispersés.
- Le chemin générique du `#else` reste intact (ni supprimé ni modifié).
- `__aarch64__` seul uniquement si ça profite aussi à Linux ARM sans API Apple ;
  le signaler « non testé hors macOS ». Dans le doute, `__APPLE__`.
- Vérifier que le build non-Apple compile encore (Docker si dispo, sinon relire
  chaque `#else`, ou `clang -target x86_64-linux-gnu -fsyntax-only`).
- Les deux chemins donnent un résultat identique (test ou mode de comparaison).

## Méthode de mesure

1. Build Release. Même scénario, même résolution, même durée pour toutes les
   mesures ; au moins 3 runs entrelacés avant/après.
2. Relever : FPS moyen, 1 % low, médiane et p99 ms/frame, temps par thread
   (cœurs CPU 0/1/2, replay GPU, rendu, audio, compilation de shaders).
   Outils : Instruments / `xctrace`, compteurs internes de WEMU.
3. Compter à part les saccades de compilation de shaders (session à froid avec
   `WEMU_SHADER_CACHE_DIR` vide vs session à chaud).
4. Établir un top 5 des goulots (zone, thread, ms/frame ou %, cause probable) et
   nommer le thread du chemin critique. Ne rien supposer d'un jeu à l'autre.
5. Ne garder que les gains mesurables et répétables.

## Non-régression (après chaque changement)

- Build sans nouveau warning, tests OK.
- Captures de frames avant/après identiques au pixel près (pas d'artefact ni de
  crash).
- Le code est partagé : rejouer le scénario MK8 (Mario Kart Stadium GP, frames
  2400-3600) pour vérifier que les gains précédents tiennent.

## Commits

- Un commit par optimisation : `perf(cpu|hle|gfx|gui|...): <résumé>`.
- Corps : cause, fix, gain avant → après, scénario, portée (toutes plateformes /
  aarch64 / macOS arm64), vérification des captures et des tests.
- Ne jamais commiter `games/`. Ne pas push sans demande explicite.

## État des optimisations

Session MK8 (commits 78ddd26..a8dd13c, M5 Pro, MK8 Mario Kart Stadium GP 1P
1280x720) : 38.5 → ~59.8 FPS moyen verrouillé à 60 Hz, ~114 FPS en
`WEMU_UNTHROTTLED=1`. Principaux leviers : buffer de socket puis mémoire
partagée pour les frames TV (macOS), accès RAM invités inline, recompilateur
AArch64 (hot/cold split, base alignée, check de slice sans load), pacing par
timer kqueue exact, cache de pipelines Vulkan persistant, glslang et validation
SPIR-V in-process, compilation VS+FS en parallèle.

Session BotW : à compléter (mesure de départ, top 5, gains, pistes abandonnées).
