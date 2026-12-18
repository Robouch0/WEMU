# License: what we chose, why, and what it means for you

WEMU's own code is under the [MIT License](../../LICENSE). This note explains that choice, what it allows and forbids, whether our dependencies are compatible with it, and who owns what the repository publishes. What we open, and why everything rather than one component, is in [CONTRIBUTING.md, What is open](../../CONTRIBUTING.md#what-is-open-and-what-we-accept).

Checked on 2026-12-18 against the build files (`core/CMakeLists.txt`, `core/cmake/*.cmake`, `gui/CMakeLists.txt`, `mobile/pubspec.yaml`).

## 1. Why MIT

| We wanted | MIT gives it | What we gave up |
|---|---|---|
| Other emulators and tools can reuse our parts (ELF/RPX loader, PowerPC instruction tables, Latte shader translation) | MIT code can be included in projects under any license: GPL (Dolphin), MPL-2.0 (Cemu), proprietary | Nothing forces a fork to share its changes back (no copyleft) |
| Joining is easy for students and occasional contributors | One page, well known, no contributor agreement to sign | No explicit patent grant, unlike Apache-2.0. Emulator code carries little patent risk, so we accepted this |
| Compatibility with our dependencies | MIT is compatible with every license we use (§3) | — |

We rejected GPL-3.0 because it would stop our components from being reused in permissively licensed projects. We rejected Apache-2.0 because its NOTICE and change-marking rules add work for every contributor in exchange for a patent clause we do not need.

## 2. What the license allows and forbids

| Someone who wants to… | Can they? | Condition |
|---|---|---|
| Use WEMU, for any purpose | Yes | — |
| Modify it and keep the changes private | Yes | — |
| Redistribute it, modified or not | Yes | Keep the copyright line and the MIT text |
| Ship WEMU code inside a **commercial, closed-source product** | Yes | Keep the copyright line and the MIT text. They do not have to publish their own code |
| Hold the authors liable, or expect a warranty | **No** | The software is provided "as is" |
| Use the name "WEMU" to promote their product | Not granted | MIT covers copyright only, not names or trademarks |
| Get any right to Nintendo games, firmware, keys or trademarks | **No** | MIT only covers what WEMU's contributors wrote ([README, License](../../README.md#license)) |

A redistributor must also respect the licenses of the dependencies they ship with WEMU (§3). For a commercial product that bundles Qt, FFmpeg or SoundTouch, the LGPL conditions below apply on top of MIT.

## 3. Dependency compatibility check

**Linked by default:**

| Dependency | How it gets in | License | Compatible with MIT? | Obligation when WEMU binaries are distributed |
|---|---|---|---|---|
| Qt 6 (Core, Gui, Quick, QuickControls2, Network) | System, dynamic | LGPL-3.0 | Yes, when linked dynamically | Ship the LGPL text; the user must be able to replace the Qt libraries. Every new Qt module must be checked: some are GPL-only |
| SoundTouch 2.4.0 | Downloaded at build time (`core/cmake/SoundTouch.cmake`), **static** | LGPL-2.1 | Yes | Static linking is allowed when users can relink with a modified SoundTouch. Publishing the complete WEMU source of the shipped version satisfies this; a binary release must say where that source is |
| FFmpeg ≥ 6 (`libavcodec`, `libavformat`, `libavutil`, `libswscale`, `libswresample`) | System, dynamic | LGPL-2.1-or-later | Yes, with an LGPL build | A build of FFmpeg with GPL options would make the distributed binary GPL. A package must bundle an LGPL build of FFmpeg |
| SDL2, SDL2_image | System | zlib | Yes | Keep the notice |
| zlib | System | zlib | Yes | Keep the notice |
| Vulkan headers and loader | System | Apache-2.0 / MIT | Yes | Keep the notices |
| glslang 16.2.0 | Downloaded at build time (`core/cmake/Glslang.cmake`), static | BSD-3-Clause, Apache-2.0 and others; the one Bison-generated file is GPL-3.0 with the Bison exception, which allows use in any project | Yes | Keep the notices |
| AMD/Decaf AddrLib | **Vendored** in `core/third_party/addrlib/` (pinned commit) | MIT | Yes | Its [LICENSE](../../core/third_party/addrlib/LICENSE) is kept next to the source |

**Optional, tooling and tests:**

| Dependency | Use | License | Compatible? |
|---|---|---|---|
| LLVM 19.1 (`WEMU_ENABLE_LLVM`) | Optional CPU compiler | Apache-2.0 with LLVM exceptions | Yes |
| GLFW, GLM | Standalone renderer `vulkan/` | zlib, MIT | Yes |
| GoogleTest | Tests only, not shipped | BSD-3-Clause | Yes |
| SPIRV-Tools, Capstone | Optional diagnostic tools | Apache-2.0, BSD-3-Clause | Yes |

**Phone GamePad app (`mobile/`):** Flutter (BSD-3-Clause), `cupertino_icons` (MIT), `sensors_plus`, `shared_preferences` and `wakelock_plus` (BSD-3-Clause). All compatible.

**Result:** no dependency stops WEMU from being MIT. Three are copyleft (Qt, FFmpeg and SoundTouch, all LGPL), and their conditions only matter when someone distributes binaries, as with our AppImage in `packaging/`.

> The inventories in [THIRD_PARTY_LICENSES.md](../../THIRD_PARTY_LICENSES.md) and [docs/legal/THIRD_PARTY_LICENSES.md](../legal/THIRD_PARTY_LICENSES.md) predate this check. They miss SoundTouch, Qt Network and two FFmpeg libraries, and still describe glslang as an optional tool. Merging them into one file is an open task.

## 4. Who owns what we publish

- **WEMU's code:** each contributor keeps the copyright on what they wrote and licenses it under MIT when their pull request is merged ([CONTRIBUTING.md, Legal](../../CONTRIBUTING.md#legal)). Hence the copyright line "WEMU contributors": there is no copyright assignment and no contributor agreement.
- **Third-party code:** stays with its authors under its own license. Vendored code keeps its license file (AddrLib).
- **Nintendo material:** never in the repository. Commercial titles used for testing stay on each developer's machine.
- **Homebrew test programs in `games/`:** small programs used by the test suites. Each one's origin and license should be listed next to it.
