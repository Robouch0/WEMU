#!/usr/bin/env bash
# Makes every job of .github/workflows/wemu-checks.yml a required status check on `dev`
# (ruleset "Dev protection"), so a pull request that fails formatting, static analysis or the
# LLVM unit-test matrix can no longer be merged. Keep the list in step with the workflow: a
# required check that no job reports blocks every pull request. Needs a GitHub account with admin rights on the
# repository (check with `gh auth status`). Pass --dry-run to print the new rules only.
set -euo pipefail

repo="${WEMU_REPO:-Robouch0/WEMU}"
ruleset="Dev protection"
checks=(
    "Full Build (core + gui)"
    "Unit Tests (ubuntu-26.04, OFF)"
    "Unit Tests (ubuntu-24.04, ON)"
    "clang-format"
    "clang-tidy"
)

id=$(gh api "repos/$repo/rulesets" --jq ".[] | select(.name == \"$ruleset\") | .id")
[ -n "$id" ] || { echo "ruleset '$ruleset' not found in $repo" >&2; exit 1; }

payload=$(gh api "repos/$repo/rulesets/$id" | python3 -c '
import json, sys
ruleset = json.load(sys.stdin)
checks = sys.argv[1:]
rules = ruleset["rules"]
status = next((rule for rule in rules if rule["type"] == "required_status_checks"), None)
if status is None:
    status = {"type": "required_status_checks", "parameters": {"strict_required_status_checks_policy": False, "do_not_enforce_on_create": False}}
    rules.append(status)
# 15368 is the GitHub Actions app: only checks reported by Actions satisfy the rule.
status["parameters"]["required_status_checks"] = [{"context": name, "integration_id": 15368} for name in checks]
print(json.dumps({"rules": rules}))
' "${checks[@]}")

if [ "${1:-}" = "--dry-run" ]; then
    echo "$payload" | python3 -m json.tool
    exit 0
fi
echo "$payload" | gh api -X PUT "repos/$repo/rulesets/$id" --input - --jq '.rules[] | select(.type == "required_status_checks") | .parameters.required_status_checks[].context'
echo "Required on dev: ${#checks[@]} checks."
