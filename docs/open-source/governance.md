# Governance, roadmap and what happens after the EIP

How decisions are made on WEMU, what is planned, and what happens to the project once the EIP ends. Last updated 2026-12-19.

## 1. Who decides

**Maintainers:** Robouch0, Igoatyouu and NicolasMelet. They are the only ones who can merge, and each one owns some areas of the code (the owners column in [tech-debt.md](../quality/tech-debt.md)).

**Approving a contribution.** These rules are enforced by GitHub, not just written down (Settings → Rules):

| Target branch | Conditions to merge |
|---|---|
| `dev` | A pull request, **1 approval** from a maintainer other than the author, and the `Full Build (core + gui)` check (build plus core and GUI tests) passing. No force-push and no deletion |
| `main` | A pull request **from `dev` only** (enforced by `check-source-branch`), **2 approvals**. No force-push and no deletion |

A maintainer approves when the change follows [CONTRIBUTING.md](../../CONTRIBUTING.md#what-is-open-and-what-we-accept), comes with tests for emulation logic, and passes CI. Changes to the areas the maintainers keep control of are discussed in an issue first.

**Settling a disagreement:**
1. The discussion stays in the pull request or the issue, with arguments that can be checked (a test, a measurement, the hardware documentation).
2. If there is still no agreement, the **owner of the area** decides (tech-debt.md table) and writes down why.
3. If the area has no owner, or the owner is the author, the decision goes to a vote of the three maintainers.

## 2. Public roadmap

Built from the [current state](../../README.md#current-state) and the [technical debt log](../quality/tech-debt.md). **Open** means outside contributions are welcome, and the starting point is given. **Maintainers** means the change touches an area the team keeps control of.

| Planned | Why | Open to contributions? |
|---|---|---|
| Missing Wii U OS functions (stubs that return 0 or a fixed value) | Titles fail silently when they rely on them (debt items 2, 16, 18) | **Open**: the session log lists the missing calls |
| Texture formats RGB5A1, RGBA4, RGB10A2 | Wrong colours in the titles that use them (item 7) | **Open**: self-contained decoders |
| Logs: real levels, and no more `printf` or `std::cout` | Real errors get lost among status lines (item 20) | **Open**, one file at a time |
| Formatting and static analysis on `gui/`, compiler warnings | Quality of the GUI code is not measured (items 11, 19) | **Open** |
| macOS back in CI | Nothing checks the macOS build any more (item 21) | Maintainers (CI) |
| Shader loops, HDR render targets, GPU-to-CPU readback | Effects and lighting missing in commercial titles (items 5, 6, 8) | Maintainers (GPU pipeline) |
| GamePad audio on the phone | The last missing part of the phone-as-GamePad feature | Open after discussion |
| First desktop release (AppImage) | Visitors look at the releases page but have nothing to install ([traffic.md](traffic.md)) | Maintainers |

Newcomer tasks are the issues labelled [`good first issue`](https://github.com/Robouch0/WEMU/issues?q=is%3Aopen+label%3A%22good+first+issue%22).

## 3. After the EIP

**Decision: WEMU will be archived cleanly.** The team keeps working on it until the end of Tek5. Once we are satisfied with the final state of the project, we will:

1. publish a final release from `main`;
2. update the status report below;
3. state in the README that the project is no longer maintained, and where to look next;
4. archive the repository on GitHub. It stays public and readable, and anyone can still fork it under the MIT License.

Until then, the rules in §1 apply: pull requests are still reviewed and merged.

So that someone else can pick the project up, the archive keeps:

- the build and tests run from the documentation alone ([README](../../README.md#building-from-source), [setup.sh](../../setup.sh));
- the quality checks stay in CI ([docs/quality/](../quality/README.md));
- the status report below stays up to date.

### Status report, for whoever picks it up

- **Works:** loading ELF/RPX files; homebrew titles, end to end; the title library; SDL2 controllers; the phone-as-GamePad app.
- **Experimental:** commercial titles (some boot and render, none is fully playable), the LLVM compiler.
- **Known gaps:** the 21 items of [tech-debt.md](../quality/tech-debt.md), each with an estimated cost and the reason it was deferred.
- **Where to start:** [architecture-overview.md](../contributing/architecture-overview.md), then [adding-a-powerpc-instruction.md](../contributing/adding-a-powerpc-instruction.md).
