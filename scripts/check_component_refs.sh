#!/usr/bin/env bash
# Fail if a YAML or README example points this repo at a git ref other than
# the branch being built, or the live integration branch those files track
# before that branch contains the commit. A device package that names an older
# branch compiles that branch's C++ against lambdas from the file it just cloned.
set -euo pipefail

branch="${GITHUB_HEAD_REF:-${GITHUB_REF_NAME:-}}"
if [[ -z "${branch}" || "${branch}" == "HEAD" ]]; then
  branch="$(git rev-parse --abbrev-ref HEAD)"
fi
if [[ -z "${branch}" || "${branch}" == "HEAD" ]]; then
  echo "Cannot tell which branch this checkout is on." >&2
  exit 1
fi

root="$(git rev-parse --show-toplevel)"
cd "${root}"

python3 - "${branch}" <<'PY'
import pathlib
import re
import sys

branch = sys.argv[1]
# The only extra ref allowed is the branch this work lands on. Anything else,
# including main or an older test branch, still fails.
live_branch = "feature/nrf24-espidf-integration"
allowed = {branch, live_branch}
repo = re.compile(r"github\.com[:/][\w.-]+/Directolor-ESPHome(?:\.git)?", re.I)
ref_line = re.compile(r"^\s*ref:\s*['\"]?([^'\"\s#]+)")
errors = []

paths = list(pathlib.Path(".").rglob("*.yaml")) + list(pathlib.Path(".").rglob("*.yml"))
readme = pathlib.Path("README.md")
if readme.is_file():
    paths.append(readme)

for path in paths:
    if any(part in {".git", ".esphome", ".github"} for part in path.parts):
        continue
    lines = path.read_text(encoding="utf-8").splitlines()
    for index, line in enumerate(lines):
        if not repo.search(line):
            continue
        ref = None
        for follow in lines[index + 1 : index + 12]:
            if follow.strip().startswith("url:") or follow.strip().startswith("- "):
                break
            match = ref_line.match(follow)
            if match:
                ref = match.group(1)
                break
        where = f"{path}:{index + 1}"
        if ref is None:
            errors.append(f"{where}: Directolor-ESPHome source has no ref")
        elif ref not in allowed:
            errors.append(
                f"{where}: ref is {ref}, expected {branch} or {live_branch}"
            )

if errors:
    print(
        f"Component ref is not {branch} or {live_branch}:",
        file=sys.stderr,
    )
    for error in errors:
        print(f"  {error}", file=sys.stderr)
    sys.exit(1)
print(f"Self-referential component refs are allowed for {branch}.")
PY
