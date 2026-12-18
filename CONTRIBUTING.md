# Contributing to WEMU

Thank you for your interest in contributing. WEMU is a Wii U emulator written in C++23, targeting Linux. The project is in early development — PowerPC instruction coverage is the most impactful area to contribute to right now.

---

## Developer documentation

Full technical documentation is available in the [project wiki](https://github.com/Robouch0/WEMU/wiki):

| Guide | Description |
|---|---|
| [Dev Environment Setup](https://github.com/Robouch0/WEMU/wiki/Dev-Environment-Setup) | Dependencies, build instructions, CLion setup |
| [Architecture Overview](https://github.com/Robouch0/WEMU/wiki/Architecture-Overview) | How the sub-projects fit together and the data flow |
| [Adding a PowerPC Instruction](https://github.com/Robouch0/WEMU/wiki/Adding-a-PowerPC-Instruction) | Step-by-step walkthrough: ISA lookup → implementation → tests |
| [ELF/RPX Loader Internals](https://github.com/Robouch0/WEMU/wiki/ELF-RPX-Loader-Internals) | `BeDecoder`, `Binary` struct, compressed sections |
| [Writing Unit Tests](https://github.com/Robouch0/WEMU/wiki/Writing-Unit-Tests) | Test fixture, `EncodedInstruction`, naming conventions |

---

## What is open, and what we accept

**The whole repository is open source under the [MIT License](LICENSE):** the emulator core (`core/`), the Qt launcher (`gui/`), the Vulkan renderer (`vulkan/`), the phone GamePad app (`mobile/`), the test suites (`core/tests/`, `tests/`), the tools and the documentation. We chose to open everything rather than one component for three reasons:

- **An emulator gets accurate through outside testing.** Every title exercises different parts of the hardware, and a small team cannot test them all. The more people run WEMU and report problems, the more accurate it gets.
- **The parts only make sense together.** The ELF/RPX loader, the PowerPC interpreter and the Latte shader translator could each be split out, but they are designed and tested as one pipeline. Splitting one out would leave either a fragment that is hard to reuse or a second codebase to keep in sync.
- **We have nothing to protect commercially.** WEMU is not a product we plan to sell. Open, documented code is also the norm for emulators, and it is the best defence of their legitimacy.

**What is not in the repository, and never will be:** Nintendo games, firmware, encryption keys, SDK files or other proprietary material (see [Legal](#legal)). The commercial titles we test against stay on each developer's machine.

### Where we welcome proposals

| Area | Where | Why it is a good place to start |
|---|---|---|
| PowerPC instructions and their tests | `core/src/cpu/instructions/`, `core/tests/` | Each instruction is self-contained, the specification defines the expected result, and a unit test proves it ([guide](docs/contributing/adding-a-powerpc-instruction.md)) |
| Wii U OS functions that are missing or stubbed | `core/src/hle/` | The log names every unimplemented call a title makes, so the work is easy to find and to check |
| Tests, documentation, error messages | anywhere | The fastest way to learn the codebase, and always useful |
| Bug reports | [Issues](https://github.com/Robouch0/WEMU/issues) | Most useful with the title, the commit, the session log and the steps to reproduce |
| Launcher and GamePad app improvements | `gui/`, `mobile/` | Mostly independent of the emulation core |
| Build fixes for other distributions | `CMakeLists.txt`, `setup.sh` | We only test on a few systems ourselves |

### What the maintainers keep control of

You can still propose changes here, but **open an issue to discuss them before writing code**:

- **The architecture and the interfaces between `core/`, `gui/` and the renderer.** A change there affects every sub-project.
- **The JIT and the GPU pipeline** (`core/src/cpu/jit/`, `core/src/gfx/`). They are tuned against benchmarks and the RPX suite, so a change must come with numbers taken before and after.
- **CI, branch rules and quality thresholds** (`.github/`, [docs/quality/](docs/quality/)). They are what protects `dev` and `main`.
- **Licensing, legal notices and new dependencies.** A mistake here affects everyone who redistributes WEMU.

### What we will not accept

- Nintendo proprietary material of any kind.
- Code copied from projects under an incompatible license. For example, Dolphin is GPL and Cemu is MPL-2.0, so neither can be copied into WEMU's MIT code.
- Fixes for a single game. A title that misbehaves points to emulation that is wrong in general, so fix the general behaviour instead.
- Changes to emulation logic without a test, or with CI failing.

---

## Workflow

- All development branches off `dev`. **Never target `main` directly.**
- Fork the repository, create a branch from `dev`, and open a pull request back to `dev`.
- Keep pull requests focused — one feature or fix per PR.
- **We aim to give a first answer to every pull request and issue within 7 days.** If you have heard nothing after that, mention a maintainer (Robouch0, Igoatyouu or NicolasMelet) in a comment.

---

## Commit messages

This project follows the [Conventional Commits](https://www.conventionalcommits.org/) specification.

Examples:
- `feat(core): add lwz instruction`
- `fix(loader): handle compressed RPX sections`
- `test(instructions): add coverage for stwu`

---

## CI checks

Every pull request runs three automated checks. All three must pass before merge.

| Check | What it verifies |
|---|---|
| **clang-format** | Code is formatted according to `core/.clang-format` |
| **clang-tidy** | No static analysis warnings in `core/src/` |
| **Unit tests** | All GoogleTest tests pass |

Fix formatting locally before pushing:

```bash
find core/src core/tests \( -name '*.cpp' -o -name '*.hpp' \) | xargs clang-format -i
```

---

## Code style

- **Standard:** C++23 for `core/`, C++20 for `gui/`, C++17 for `vulkan/`
- **Indentation:** 4 spaces, 120-column limit (see `core/.clang-format`)
- **Comments:** only when the *why* is non-obvious — no descriptive or task-reference comments
- **Namespaces:** implementation code lives under `Core::Instruction`, `Core::`, `Utils::`, etc.

---

## Legal

By submitting a pull request, you confirm that:

- you created the contribution yourself, or otherwise have the necessary rights to submit it;
- the contribution may be distributed as part of WEMU under the [MIT License](LICENSE);
- the contribution does not contain code or other material copied from Nintendo proprietary software, SDKs, firmware, games, documentation, or other sources that WEMU does not have permission to redistribute.

Do not submit Nintendo firmware, game data, ROMs, cryptographic keys, proprietary SDK headers or source code, copyrighted Nintendo assets, or other proprietary Nintendo material.

Third-party open-source code may only be introduced after its license has been checked for compatibility with WEMU. If a pull request introduces a new dependency, update [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) as part of the same pull request.
