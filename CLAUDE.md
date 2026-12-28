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
  mesurer), `WEMU_SHADER_CACHE_DIR=<dossier vide>` (session à froid),
  `WEMU_METAL4_PIPELINES=1` (pipelines Metal 4, macOS 26, allumés par l'application sur
  Apple Silicon, `=0` les coupe ; avec le cœur seul, à poser pour la préparation des
  shaders et pour le jeu), `WEMU_LAG_LOG=0` (coupe le journal des lags).
- Journal des lags : `~/.cache/wemu/spirv/lags-*.txt`, un fichier par jeu, écrit à chaque
  partie. Chaque image en retard y est notée avec sa cause (`docs/features/lag-log.md`).
  C'est le premier endroit où regarder quand un joueur signale une saccade.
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

Session BotW (M5 Pro, sanctuaire de la Renaissance, images 1340-1800,
`botw-walk.json`, sans limite, cache chaud) : 4,8 → 18,8 FPS en moyenne, médiane
208 → 47 ms. Même série sur MK8 (images 2400-3600) : 53,1 → 97,4 FPS sans limite,
53,0 → 59,9 FPS verrouillé à 60 Hz.

Goulots de départ, tous sur le thread de replay (chemin critique) :
1. draws repassés en logiciel (index de sommet, couleur masquée relue, cubes
   mixtes GPU/CPU, opcodes manquants) ;
2. draws multi-cibles rejoués une passe par cible, avec 1550 copies de profondeur
   par image ;
3. attente du GPU pour chaque image TV ;
4. 440 passes plein écran par image, fermées à chaque texture rendue relue ;
5. tableaux de textures sondés et volumes 3D décodés à chaque draw.

Rendu : les exports de couleur suivent `CB_SHADER_MASK` (l'export 3 de BotW va
dans la cible 3). C'était la cause des stries, du voile et des lumières absentes.

Session BotW 2 (décembre 2026, commits 74671d8..125d463, M5 Pro, sans limite, cache chaud,
séries entrelacées contre ec0e721) :

Médiane des runs ; la pire image est celle de tous les runs.

| Scène | FPS moyen | médiane (ms) | 1 % low (FPS) | pire image (ms) |
|---|---|---|---|---|
| BotW, sanctuaire, images 1340-1800 (3 runs) | 18,7 → 32,9 | 46,9 → 29,8 | 2 → 18 | 694 → 66 |
| BotW, lac, joueur qui court (2 runs) | 14,9 → 31,7 | 41,3 → 31,6 | 1,5 → 25 | 654 → 40 |
| BotW, forte pluie, joueur qui court (2 runs) | 14,4 → 32,6 | 58,2 → 28,8 | 2 → 21 | 738 → 48 |
| MK8, scénario officiel (3 runs) | 95 → 107 | 10,3 → 9,1 | 29 → 60 | 108 → 358 |
| MK8, kart conduit (6 runs) | 109 → 128 | 9,0 → 7,6 | 50 → 42 | 145 → 168 |
| MK8, kart conduit, 60 Hz (4 runs) | 59,9 → 59,7 | 16,7 | 42 → 40 | 65 → 173 |

Les images longues de MK8 sont celles qui compilent un shader ou un pipeline jamais vu :
elles font tout l'écart du 1 % low. Une fois le cache rempli, les deux versions en ont
autant, et le 60 Hz donne 59,8 FPS et un 1 % low de 41 → 44. À froid, le temps perdu
dans ces images passe de 5,8 à 3,7 s par course en validant les shaders sur un autre
thread (125d463, non compris dans le tableau). BotW était monté à 38,6 FPS au
sanctuaire (8e85f43) ; les corrections de rendu qui ont suivi (particules, cibles
données au CPU) en ont repris une partie.

Principaux leviers :
1. chaque draw multi-cibles rejoué une seule fois avec toutes ses cibles ; une
   cible relue par ses propres draws copiée une fois par vidage de cache GX2 ;
2. textures liées sans recopier leur surface ; offsets de texels, tableaux
   16 bits, passes de profondeur seule et textures de sommet absentes traités
   par le GPU au lieu du CPU ;
3. recompilateur AArch64 : registres invités gardés dans des registres hôtes au
   sein d'un bloc, chemins lents partagés (code compilé par session BotW :
   1100 → 204 Mo, vidages du tampon 10 → 2), accès direct à l'arène overlay.

Rendu corrigé : personnages enfoncés dans le sol et herbe absente (microcode de
fetch shader ou de shader modifié sur place, draws instanciés), bandes dans le
ciel (textures 3D en tuiles épaisses), particules qui échantillonnent des
textures, couches de tableaux flottants 16 bits, couleurs sRGB de MK8 (commit de
Hugo repris de `dev`), eau blanche des lacs.

Cibles linéaires : une cible couleur linéaire arrive en mémoire invitée deux
swaps après son envoi. Celles que seul le CPU lit (jamais échantillonnées, jamais
retirées du cache de données) et dessinées tôt dans l'image arrivent au
`GX2DrawDone`, comme sur console. Les autres gardent une image de retard : c'est
un écart connu, sans effet visible trouvé.

Scènes de BotW vérifiées à l'œil : sanctuaire, plateau, plaine, village, fontaine,
montagne, boss, lac, nuit, pluie, orage, menus. Sans capture de vraie Wii U, ni
l'exposition ni la teinte exacte (verdâtre par temps couvert) ne peuvent être
jugées.

Reste à faire :
- BotW est limité à la fois par le CPU invité (~22 à 28 ms par image) et par le
  replay (~26 à 30 ms) : passer nettement au-dessus de 30 FPS demande de traiter
  les deux ;
- à-coups au premier passage d'un effet : un shader jamais vu prend ~70 ms à compiler, puis
  ~45 ms pour son pipeline, et le thread d'enregistrement l'attend. Au premier lancement,
  une course de MK8 en a encore une trentaine de plus de 100 ms (440 ms au pire) ;
- textures sRGB lues par un vertex shader : pas décodées ;
- 3 tests échouent toujours avec `WEMU_TEST_VULKAN=1` sous MoltenVK (deux sur les
  NaN, un sur les coins de cube) ;
- compilation Linux non vérifiée (ni Docker ni Podman sur la machine) : `#else`
  relus seulement.

Fusion de `dev` (23 décembre 2026, 24 commits, comparée à 125d463) :
- cache chaud, FPS médians des runs : MK8 conduit 130 → 131, officiel 110 → 114, conduit à
  60 Hz 59,8 → 60,0 (la cadence fixe rattrape une image en retard), BotW lac 31,5 → 31,8,
  pluie 32,6 → 32,8, sanctuaire 32,7 → 32,7 ;
- images : BotW identique au pixel près au sanctuaire et au plateau (Link qui court), à
  moins de 0,01 % des pixels près sous la pluie. Au lac (0,4 % des pixels) et sur le
  deltaplane de MK8, l'écart vient du registre de face avant (00b3ada), qui éclaire enfin
  les faces arrière : sans lui, le lac redevient identique ;
- tout premier lancement (macOS n'a jamais vu les shaders), MK8 conduit : gel au chargement
  du circuit 34,6 → 24,5 s, temps perdu en course 19,9 → 14,6 s, grâce aux pipelines
  compilés en parallèle (33,6 et 17,3 s avec `WEMU_PIPELINE_THREADS=0`) ;
- puis, sous MoltenVK, shaders compilés sans se bloquer entre threads : son cache de
  pipelines garde un verrou pendant la compilation (`MVKPipelineCache::getShaderLibrary`).
  Le cache commun ne sert plus qu'aux shaders des sessions passées, les nouveaux vont dans
  64 caches fusionnés à la sauvegarde. Premier lancement : gel de MK8 25 → 6 s, temps perdu
  en course 14 → 10 s ; BotW jusqu'au lac, temps perdu 51 → 21 s, pire gel 10,9 → 2,3 s ;
- les captures des buffers se font pendant le rendu de l'image précédente, sauf quand le
  jeu dessine dans des cibles linéaires : elles doivent d'abord arriver en mémoire ;
- le cache de binaires de pipelines (`PipelineBlobStore`) reste éteint sur macOS, où
  `PipelineCacheStore` garde un seul fichier ; `WEMU_PIPELINE_CACHE_DIR` l'allume.

Réglages d'affichage en jeu (menu pause, 23 décembre 2026) :
- FPS, synchro verticale, agrandissement MetalFX et génération d'images, gardés d'une partie à
  l'autre. Par défaut, l'affichage est le même qu'avant ;
- synchro coupée : plus de limite de FPS (commande `FrameLimit` envoyée au cœur), comme les autres
  émulateurs. MK8 conduit passe de 60 à 137 FPS, mais les jeux comptent leur temps en images : MK8
  va donc deux fois trop vite. BotW reste à 30 FPS, la machine n'en calcule pas plus. Le son est
  accéléré sans changer de hauteur au lieu d'être coupé ;
- une image part alors à l'écran dès son arrivée. `DisplaySync.mm` ne change le `swapInterval` de la
  fenêtre qu'à l'arrivée d'un `UpdateRequest` : une demande encore en attente de l'écran bloquerait
  toutes les suivantes, et le jeu avec elles ;
- MetalFX (`MetalFxUpscaler.mm`) agrandit l'image 720p reçue par la fenêtre, le rendu du jeu ne
  change pas : 1,2 ms de GPU en 2560x1440, sans perte de FPS. Contours plus nets, mais le grain
  de l'eau de BotW ressort aussi ;
- génération d'images (`MotionSmoother`, `MetalFrameGenerator.mm`, macOS 15.4) : une image calculée
  entre deux images du jeu, éteinte par défaut. À l'écran, BotW (lac, Link qui court) passe de 29,2
  à 59,6 images par seconde et MK8 conduit de 59,7 à 119,0. Coût : 10 à 12 ms de GPU par image, 1 FPS
  du jeu sur BotW (30,8 → 29,7, aucun sur MK8), et l'image réelle s'affiche 20 à 30 ms plus tard. Il faut un écran deux
  fois plus rapide que le jeu, sinon elle ne s'active pas (MK8 sur un écran 60 Hz) ;
- le mouvement est estimé par `VTOpticalFlow` en demi-résolution (4,5 ms, aussi bon qu'en pleine
  résolution), puis `FrameGenerator.metal` déplace les vrais pixels. Écart avec la vraie image du
  milieu, une image sur deux retirée (PSNR, mélange simple → générateur) : MK8 20,2 → 23,3 dB, BotW à
  terre 22,7 → 26,9 dB. `VTLowLatencyFrameInterpolation` est plus rapide (4 ms) mais rend Link flou ;
  `VTFrameRateConversion` est aussi net mais prend 25 à 30 ms. Défauts restants : bords crénelés sur
  ce qui passe très vite près de la caméra ;
- le jeu n'attend jamais la génération : une image prise par `MotionSmoother` est confirmée au cœur dès
  sa réception, et ce qui serait en retard est jeté. Quand la confirmation attendait l'affichage, un
  à-coup allongeait le délai entre deux images, qui ralentissait le jeu, qui allongeait le délai : MK8
  restait à 30 FPS (60 à l'écran) plusieurs secondes. Si la machine ou l'écran ne suit pas, la
  génération s'arrête 5 s, puis de plus en plus longtemps.

Session BotW 3 (28 décembre 2026, commits 013905a..2b5465f, comparée à 2102232, sans limite, cache chaud) :
- BotW, village, Link qui court (images 1220-1460) : 20,4 → 23,9 FPS, médiane 47,9 → 41,4 ms. MK8 conduit
  ne change pas (~130 FPS). Point de départ des autres scènes : lac 30,3 FPS, sanctuaire 35,5 ;
- leviers : lectures de texture « quad entier » traduites au lieu d'être refusées (20,4 → 23,2), code des
  écritures et de la pile réduit de 30 % par une table des pages (23,3 → 23,9) ;
- vitesse de BotW : le jeu demande 60 Hz et avance ses minuteurs de 1/30 s par image. À 60 FPS il va donc
  deux fois trop vite, et trop vite dès qu'il dépasse 30 FPS. Le joueur peut limiter chaque jeu à 30 ou
  60 FPS (fiche du jeu et menu pause, éteint par défaut) : à 30, BotW a la bonne vitesse. Des patchs de
  vitesse externes ne viendront que quand BotW tiendra vraiment 60 FPS ;
- goulots du village, en ms par image : CPU invité ~41 (un seul thread hôte pour les trois cœurs ; par cœur
  18,5 / 11,6 / 12,7), replay ~29 à 36 (profil plat, ~9 µs par draw, 3900 draws), GPU ~22 à 24. MoltenVK ne
  prend que ~3 ms, hors du chemin critique : un rendu Metal natif n'accélérerait rien aujourd'hui ;
- le code recompilé est plat lui aussi (1000 blocs pour 66 % du temps) et attend surtout les données et les
  branchements : le raccourcir encore rapporte peu. Atteindre 60 FPS demande de vrais cœurs parallèles, pour
  le CPU invité et pour le replay, plus ~8 ms de moins sur le GPU.

Cœurs de la Wii U en parallèle (`docs/features/parallel-cores.md`) : un thread hôte par cœur, un seul verrou
autour du HLE et de l'ordonnanceur. Activé par l'application sur Apple Silicon (`WEMU_PARALLEL_CORES=0` le
coupe), à demander ailleurs et avec le cœur seul (`WEMU_PARALLEL_CORES=1`). Sans limite, cache chaud, une
partie par mesure :
- MK8 conduit 119 → 143 FPS (médiane 7,2 → 6,0 ms) ; BotW, village 23,8 → 24,9 FPS (41,3 → 38,2 ms) ; lac
  inchangé (32,4 → 32,3 ms) ;
- le CPU invité ne limite plus BotW : au village, le thread principal attend le replay la moitié du temps, et
  le replay est occupé à 95 %. Aller plus loin demande de paralléliser le replay ;
- vérifié : village, lac et pluie de BotW jusqu'à l'image ~1400, 5000 images depuis l'introduction, 13 000
  images de MK8 avec la vidéo du menu et trois pauses. Pas essayé sous Linux ;
- l'application retire les variables `WEMU_*` avant de lancer le jeu, sauf `WEMU_UNTHROTTLED`,
  `WEMU_PARALLEL_CORES`, `WEMU_PARALLEL_REPLAY` et `WEMU_METAL4_PIPELINES` : une autre option posée devant `appgui` ne fait rien, sans message ;
- mode coupé, les médianes de MK8 sont les mêmes qu'avant (7,1 / 7,5 / 7,2 contre 7,5 / 7,0 / 7,2 ms).

Replay (28 décembre 2026, commits db62f43..59c8479, cœurs parallèles, sans limite, cache chaud, une partie
par mesure) :
- travail refait à chaque draw supprimé (index déjà décodés, constantes copiées par vecteur, écritures dans
  l'arène overlay suivies, moins d'allocations, draws libérés par le thread d'enregistrement) : BotW, village
  24,9 → 30,8 FPS, médiane 38,2 → 31,8 ms ;
- `WEMU_PARALLEL_REPLAY=1` (éteint par défaut, `docs/features/parallel-replay.md`) : les particules de BotW,
  30 à 40 passes de stream-out par image, sont calculées par quatre threads au plus. Village 32,0 → 30,6 ms,
  lac 29,5 → 27,2 ms, MK8 conduit sans perte. Elles prenaient 17 % du thread de replay, 4 % maintenant ;
- `WEMU_STREAMOUT_VERIFY_EVERY=1` recalcule chaque passe en série et compare les octets : 30 761 passes égales ;
- essayé sans gain, retiré : copier les buffers d'une image pendant le replay de la précédente même quand le
  jeu dessine dans des cibles linéaires ; suivre les écritures des textures 3D au lieu de les comparer ;
- au village, le thread de replay reste occupé à 90 % et celui d'enregistrement à 60 %. Le plus gros bloc est
  l'envoi des draws (`renderImpl`, ~26 %, ~8 ms) : le mettre sur son propre thread demande des résultats
  différés, car chaque draw dépend de la version des images laissée par le précédent. Le GPU (22 à 24 ms)
  limiterait alors le village à ~40-45 FPS.

Shaders préparés, niveau « Récents » (`docs/features/shader-preparation.md`) : tout premier lancement,
shaders inconnus de macOS, un passage par mesure, recettes venues d'une partie du même scénario (meilleur cas) :

| Session entière | images > 100 ms | temps perdu | pire image | préparation |
|---|---|---|---|---|
| MK8 conduit | 50 → 3 | 18,8 → 1,0 s | 5,9 → 0,7 s | 513 pipelines, 9,6 s, 69 Mo |
| BotW, lac | 63 → 13 | 23,7 → 3,6 s | 1,8 → 0,4 s | 605 pipelines, 11,0 s, 72 Mo |

Tous les shaders d'un jeu préparés sans y avoir joué (28 décembre 2026, commits 23e262b..2e49a02) :
- le shader final ne dépend presque plus de l'état du draw (23e262b) : au lac de BotW, les fichiers du jeu
  donnent maintenant 591 des 602 pipelines rencontrés, au lieu d'un shader de pixels sur cinq ;
- les fichiers disent aussi quels programmes vont ensemble (archives `BAHS`, `FSHA`, `GFD`, et effets `EFTB`,
  dont chaque émetteur nomme ses programmes par numéro) ;
- `WEMU_METAL4_PIPELINES=1` compile chaque paire une seule fois pour tous ses états. macOS plafonne chacun de
  ses fichiers de shaders compilés à 1 Go, puis n'y ajoute plus rien, sans message : les paires sont donc
  gardées dans nos propres archives (`metal-*/pairs-*.archive`) ;
- préparation complète depuis zéro : BotW 49 212 pipelines, 10 min 05 s, 6,6 Go (4 non traduits) ; MK8 39 947
  pipelines, 4 min 15 s, 2,4 Go. Elle peut être arrêtée et reprise ;
- premier lancement après cette préparation, shaders inconnus de macOS, un passage par mesure, sans limite :

| Session entière | images > 100 ms | temps perdu | pire image |
|---|---|---|---|
| MK8 conduit | 46 → 3 | 16,6 → 1,2 s | 5,5 → 0,6 s (29 ms en course) |
| BotW, lac | 72 → 5 | 28,9 → 2,6 s | 2,2 → 1,7 s |
| BotW, village | 11 (pas de référence à vide) | 3,5 s | 1,7 s |
| BotW, pluie | 10 (pas de référence à vide) | 3,4 s | 1,7 s |

- la pire image de BotW est au chargement du titre : cinq paires non prévues, ~1,5 s chacune, compilées ensemble,
  toujours les mêmes. Une sixième coûte 0,46 s en jeu. Au premier lancement, le 1 % low reste donc loin de la
  médiane : MK8 45 FPS pour 162, BotW 4 à 10 FPS pour 35 à 43. Trouver d'où viennent ces six paires est la suite ;
- plantage de Metal en préparation : deux threads qui compilent le même shader dans la même archive. Le code d'un
  shader de sommets dépend des sorties que le shader de pixels **utilise** vraiment, ce que sa source ne dit pas :
  ne jamais alléger le verrou de `MetalPipelines` sur cette base (essayé, plantage après 36 000 pipelines) ;
- profondeur 16 bits gardée en 16 bits (b76b8cd) : BotW, village 32,5 → 26,6 ms, lac 29,7 → 23,4 ms ;
- à chaque image, les particules de BotW lisent la profondeur sur le CPU ; elle repartait ensuite vers le GPU
  pour chacune des quatre cibles du draw suivant (ef59d84 : lac 23,2 → 22,4 ms, 2 à 5 % selon la paire de parties). C'était aussi 5 shaders de plus par effet, que les
  fichiers ne pouvaient pas prévoir ;
- reste non prévu : bords de texture que Metal ne sait pas exprimer, programmes à plus de 16 textures (15 sur
  7106 dans BotW, aucun dans MK8), tableau de textures là où le microcode attend une texture simple.

Pièges de mesure :
- le dossier `WEMU_SHADER_CACHE_DIR` doit être en droits 700, sinon le cache est
  ignoré sans message. Vérifier qu'un `vk-pipeline-*.cache` y est écrit en fin de
  session. Un cache par version comparée, chauffé par deux passages ;
- depuis d5da884, un `WEMU_SHADER_CACHE_DIR` vide est un vrai départ à froid sur macOS : ce que
  Metal compile est gardé dans ce dossier, par jeu (`metal-*`). Le dossier dépend du chemin du
  `.rpx` : une copie du jeu ailleurs repart de zéro. Avant, ce cache était commun à tous les
  programmes ;
- pour rejouer un premier lancement, copier un cache préparé (`cp -Rcp`) dans un dossier dont le
  chemin a **la même longueur** : sinon macOS ne relit pas ses bibliothèques et chaque shader
  coûte ~60 ms, comme à froid, sans message ;
- mesurer avec un joueur qui bouge : `mk8-stadium-gp.json` laisse le kart arrêté.
  `mk8-drive.json` (images 2400-4200) conduit, `botw-run.json` (images 1520-1820)
  fait courir Link depuis une sauvegarde en plein air ;
- dans `botw-walk.json`, l'événement de chargement tombe à l'image ~1316 ou ~1497
  selon les runs et l'écran reste noir jusqu'à ~1500 : comparer des runs qui ont
  suivi la même trajectoire ;
- les pics des images 1690-1770 n'étaient pas une attente du GPU, mais du temps CPU
  sur le thread de replay, puis des vidages du tampon du recompilateur ;
- lancer une seule mesure à la fois, sans compilation en parallèle ;
- `QT_WEMU_SESSION_PROBE` mesure l'application entière : donner un dossier `settings`, sinon elle
  lit les vrais réglages du joueur. Une fenêtre recouverte n'affiche rien, donc ses images
  manquent dans `frames.csv`. `shown.csv` donne l'heure de chaque image montrée, générées
  comprises. `captureEvery` arrête le jeu 0,8 s à chaque capture : jamais pendant une mesure ;
- regarder aussi les FPS de chaque seconde sur toute la session, pas seulement la moyenne d'une plage
  stable : la chute à 30 FPS de la génération d'images commençait à un à-coup, avant la plage mesurée ;
- `WEMU_FRAME_PROFILE=1` lit l'horloge à chaque appel système : ~10 % du thread du CPU invité dans le profil,
  qui n'existent pas dans une partie normale ;
- la course de MK8 conduite varie d'une partie à l'autre : une image longue isolée est presque toujours un
  shader jamais rencontré. Comparer l'heure des nouveaux `.spv` du cache avant de l'attribuer à un changement ;
- BotW suit deux ou trois trajectoires selon les parties : comparer les captures sur plusieurs parties de
  chaque version, et seulement entre trajectoires égales. Une version peut tomber plus souvent sur l'une
  d'elles sans que le rendu soit en cause : une comparaison octet par octet dans le jeu tranche ;
- fenêtre recouverte : `frames.csv` s'arrête aussi, et `summary.json` compte une image mesurée de moins.
