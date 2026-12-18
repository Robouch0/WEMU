# Measuring the opening

What GitHub tells us about who looks at WEMU and who takes part. GitHub only keeps traffic for **14 days**, so each snapshot below has to be recorded when it is taken. Source: the repository's Insights → Traffic page, also available from the GitHub API (`/traffic/views`, `/traffic/clones`, `/traffic/popular/*`).

## Snapshot of 2026-12-18 (window: 2026-12-04 to 2026-12-17)

| Measure | Total | Unique |
|---|---|---|
| Page views | 242 | 86 |
| Clones | 467 | 149 |

Clones include automated checkouts (CI runners, mirrors), so they overstate the number of people.

**Busiest days:** 2026-12-04 (104 views, 24 visitors) and 2026-12-09 (33 views, 15 visitors). Clones peaked on 2026-12-06 (167) and 2026-12-12 to 12-13 (85 clones, 63 unique).

**Where visitors came from:**

| Referrer | Views | Unique |
|---|---|---|
| reddit.com (and the Reddit app) | 39 | 27 |
| github.com | 11 | 9 |
| Google | 8 | 8 |
| DuckDuckGo, Brave Search | 2 | 2 |
| ufl.instructure.com (a university course platform) | 1 | 1 |

Reddit brings more visitors than all other sources combined.

**Most visited pages:** the home page (89 views, 61 unique), the tags (12) and releases (8) pages, the GamePad app test release (6), and the `core/` source tree (12).

## Over the whole project (as of 2026-12-18)

| Measure | Value |
|---|---|
| Stars | 31 |
| Forks | 5 (Aluxray, gr4kus2, mattgod56, ManuelR-T, Audquisha) |
| Outside contributors | 4 people, 4 pull requests, 3 merged ([contributions.md](contributions.md)) |
| Issues or discussions opened by outsiders | 0 |

**Stars per month:**

| 2026-01 | 02 | 03 | 04 | 05 | 06 | 07 | 08 | 09 | 10 | 11 | 12 (to the 18th) |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | 1 | 0 | 4 | 4 | 0 | 2 | 0 | 11 | 1 | 1 | 6 |

## What this tells us

- People see WEMU, mostly through Reddit, but few take part: every outside contribution is a pull request, and no outsider has opened an issue or a discussion. The next step is making it easier to report a problem (issue templates for bugs and title compatibility).
- The `releases` and `tags` pages are visited although the only release is a test build of the GamePad app. A first versioned desktop release would give these visitors something to install.
