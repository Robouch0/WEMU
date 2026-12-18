# External contributions

Every contribution from someone outside the core team (Robouch0, Igoatyouu, NicolasMelet), with the request, the exchanges, our review and the decision. The links lead to the full threads on GitHub. Last updated 2026-12-18.

## Summary

| # | Pull request | Contributor(s) | Type | First answer | Decision |
|---|---|---|---|---|---|
| C1 | [#262 LBZU](https://github.com/Robouch0/WEMU/pull/262) | gr4kus2 | Instruction and tests | 21 min | Merged 2026-05-07 |
| C2 | [#260 FABS](https://github.com/Robouch0/WEMU/pull/260) | mattgod56 | Instruction and tests | 24 min | Changes requested, then merged 2026-06-09 |
| C3 | [#274 fcmpu](https://github.com/Robouch0/WEMU/pull/274) | ManuelR-T | Instruction, shared decoding helpers | same day | Two rounds of changes requested, merged 2026-06-07 |
| C4 | [#294 STBU tests](https://github.com/Robouch0/WEMU/pull/294) | Audquisha | Added tests | 3 days | Changes requested, **waiting for the contributor** |

4 outside people have contributed through 4 pull requests: 3 merged, 1 open.

## C1: #262, LBZU instruction (gr4kus2)

- **Request (2026-05-07 09:46 UTC):** implements LBZU, closing the newcomer issue [#254](https://github.com/Robouch0/WEMU/issues/254). The author, a student at Université Paris-Cité, says this is their first contribution and asks whether the tests should also check the word size, as the LBZ tests do.
- **Review:** NicolasMelet, Igoatyouu and Robouch0 approved within 25 minutes. Robouch0: "Thanks for the contribution! Means a lot to us".
- **Decision:** merged 2026-05-07 10:22, 36 minutes after opening. Contributor: "It's my first time contributing, glad it helped!"
- **What we should have done better:** nobody answered the question about word-size tests before approving.

## C2: #260, FABS instruction (mattgod56)

- **Request (2026-05-07 08:44 UTC):** implements FABS, closing newcomer issue [#251](https://github.com/Robouch0/WEMU/issues/251). The author is a 5th-year Epitech student outside the team.
- **Review:** Igoatyouu approved at 09:08. Robouch0 **requested changes** at 09:14: "Run clang-format to enforce our coding style rules, or the GitHub action will not pass. But great work!"
- **Exchange:** the contributor answered within a minute and pushed the fix at 09:16.
- **Decision:** approved and merged on 2026-06-09, after a merge from `dev`.
- **What we should have done better:** the fix arrived in 2 minutes, but the merge took 33 days.

## C3: #274, `fcmpu` and floating-point decoding helpers (ManuelR-T)

- **Request (2026-05-14):** adds the shared decoding helpers for floating-point A-form instructions, and `fcmpu`.
- **Review:** two rounds of changes requested on hardware accuracy, detailed in [code-review.md §3](../quality/code-review.md#3-pr-274--fcmpu-two-review-rounds-on-hardware-accuracy).
- **Decision:** merged 2026-06-07.

## C4: #294, STBU tests (Audquisha), open

- **Request (2026-11-03):** adds test cases for STBU, the last step of newcomer issue [#253](https://github.com/Robouch0/WEMU/issues/253).
- **Review (2026-11-06):** Robouch0 asked for the clang-format errors to be fixed, with a link to the failing CI job. This is a **request for changes**: our CI blocks unformatted code ([regressions.md, CI-04](../quality/regressions.md)).
- **Exchange:** the contributor answered on 2026-11-10 that they would fix it. Nothing has been pushed since.
- **Next step:** follow up on the pull request. If there is no answer, finish the formatting ourselves on top of their commit, so they keep the credit.

## What the record shows

- **Response time:** a first answer within half an hour on C1 and C2, the same day on C3, and 3 days on C4.
- **Delay before merging:** our main weakness. C2 waited 33 days after its fix.
- **Formatting:** clang-format is the most common reason we request changes (C2, C4). CONTRIBUTING.md gives the command to run before pushing.
- **No reasoned rejection yet:** every proposal so far has been accepted, sometimes after changes.

## Thank you

WEMU is better thanks to these outside contributors:

- **gr4kus2**: LBZU instruction and its tests
- **mattgod56**: FABS instruction and its tests
- **ManuelR-T**: floating-point A-form decoding and `fcmpu`
- **Audquisha**: STBU tests (in review)
