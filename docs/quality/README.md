# Quality: where everything is

How WEMU proves that its code works, holds up and stays maintainable. Each line below is one deliverable of the "Ensure quality" objective (EIP Technical Track, Tech 5) and where to find it.

| Deliverable | Where |
|---|---|
| Testing policy: critical path, strategy, coverage target, team conventions | [testing-policy.md](testing-policy.md) §1 (critical path and targets), §2 (strategy), §5 (conventions, rules for pull requests) |
| Coverage report, with the share on the critical path | [testing-policy.md §3](testing-policy.md#3-code-coverage), the [PDF report](analysis/coverage-report-2026-11-15.pdf) and the per-file [list](analysis/coverage-2026-11-15.txt); later measurements are the `coverage-report` artifacts of the [Coverage workflow](https://github.com/Robouch0/WEMU/actions/workflows/coverage.yml) |
| Integration test covering a full flow | [testing-policy.md, Automated integration test](testing-policy.md#automated-integration-test) (`core/tests/system/test_title_boot.cpp`, every pull request) and the [RPX suite](../../tests/rpx-suite/README.md) |
| Regressions caught, with dates and the tests concerned | [regressions.md](regressions.md): CI-01 to CI-05, LDR-01 to LDR-05, COV-01 to COV-07, BOOT-01, REG-01 to REG-07 |
| Input validation and error handling | [testing-policy.md §4](testing-policy.md#4-input-validation-and-resilience): every external input, ten anticipated failures, behaviour when a dependency goes down, logs |
| Resilience scenarios and their results | [testing-policy.md, Resilience scenarios](testing-policy.md#resilience-scenarios): R1 to R6, expected and actual results |
| Continuous integration history | <https://github.com/Robouch0/WEMU/actions> (figures in [testing-policy.md, Pipeline history](testing-policy.md#pipeline-history)) |
| Cases where the pipeline blocked a broken change | [regressions.md §3](regressions.md#3-regressions-caught-by-ci-before-merge): CI-01 to CI-05, each with the failed run, the fix and the passing run |
| Static analysis reports, initial and final; rules adopted and disabled | [static-analysis.md](static-analysis.md) and the raw reports in [analysis/](analysis/) |
| Pull request history and review comments | <https://github.com/Robouch0/WEMU/pulls?q=is%3Apr>, per-reviewer figures in [testing-policy.md §5](testing-policy.md#branch-protection--review-policies), reviews that changed the code in [code-review.md](code-review.md) |
| Technical debt log | [tech-debt.md](tech-debt.md): impact, why it is deferred, rough cost and owner of each item |

## Running the checks yourself

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel
ctest --test-dir build --output-on-failure      # core, integration and GUI tests
tests/rpx-suite/run.py                          # functional and performance suite (GPU + Wii U toolchain)
```

Coverage and static analysis: [testing-policy.md §3](testing-policy.md#reproducing-coverage-locally) and [static-analysis.md §7](static-analysis.md#7-reproducing-the-measurements).
