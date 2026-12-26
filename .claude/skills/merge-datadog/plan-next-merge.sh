#!/usr/bin/env bash
# Work out which dd-trace-dotnet version to merge next, and on top of what.
#
# Open merge PRs ("merge datadog vX.Y.Z") form a stack: the lowest version targets
# main, each following one targets the branch of the previous one. The next merge
# goes on top of the stack, or on main if there are no open merge PRs.
#
# Prints the open stack, then PREVIOUS=, NEXT= and BASE= lines. NEXT is empty if
# upstream has no newer minor version. Fails if the open PRs don't form one stack.
set -euo pipefail

REPO="grafana/pyroscope-dotnet"
script_dir="$(cd "$(dirname "$0")" && pwd)"

previous=$("$script_dir/find-previously-merged-version.sh" | tail -1)
if [ -z "$previous" ]; then
  echo "ERROR: no merged datadog version found on upstream/main." >&2
  exit 1
fi

# version, PR number, head branch, base branch; lowest version first.
# Only branches of this repo count: a PR from a fork can't be stacked on.
stack=$(gh api --paginate "repos/${REPO}/pulls?state=open&per_page=100" --jq '
  .[]
  | select(.head.repo.full_name == "'"$REPO"'")
  | select(.title | test("^merge datadog v[0-9]+\\.[0-9]+\\.[0-9]+$"))
  | [(.title | ltrimstr("merge datadog ")), .number, .head.ref, .base.ref] | @tsv' | sort -V)

base="main"
echo "Merged on main: ${previous}"
if [ -n "$stack" ]; then
  echo "Open merge PRs:"
  while IFS=$'\t' read -r version number head pr_base; do
    echo "  ${version}  #${number}  ${head} -> ${pr_base}"
    if [ "$pr_base" != "$base" ]; then
      echo "ERROR: #${number} targets '${pr_base}', expected '${base}'. Fix the stack first." >&2
      exit 1
    fi
    if [ "$(printf '%s\n' "$previous" "$version" | sort -V | tail -1)" != "$version" ] ||
       [ "$previous" = "$version" ]; then
      echo "ERROR: #${number} merges ${version}, but ${previous} is already merged below it." >&2
      exit 1
    fi
    previous="$version"
    base="$head"
  done <<<"$stack"
fi

IFS=. read -r major minor _ <<<"${previous#v}"
next=$(git ls-remote --tags --refs dd-trace-dotnet "refs/tags/v${major}.$((minor + 1)).*" |
  sed -nE 's#^.*refs/tags/(v[0-9]+\.[0-9]+\.[0-9]+)$#\1#p' | sort -V | tail -1)

echo "PREVIOUS=${previous}"
echo "NEXT=${next}"
echo "BASE=upstream/${base}"
