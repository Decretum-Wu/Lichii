#!/usr/bin/env bash
# Decides whether the hourly nightly job starts a nightly build of a branch. It does not when the
# nightly tag already points at the branch head, or when a nightly run of that head is queued,
# running or finished, a failed one included: a failing head is not rebuilt every hour, only once
# the branch moves or a run is forced. A cancelled run does not count.
#
# usage: nightly-check.sh <branch> [force]
# Prints sha=<head> and dispatch=true|false, for $GITHUB_OUTPUT, and the reason on stderr.
set -euo pipefail

branch=$1 force=${2:-false}
repo=${GITHUB_REPOSITORY:?}

head=$(gh api "repos/$repo/commits/$branch" --jq .sha)
echo "sha=$head"
if [ "$force" = true ]; then
    echo "Forced: building $branch at $head" >&2
    echo "dispatch=true"
    exit 0
fi

published=$(gh api "repos/$repo/git/ref/tags/nightly" --jq .object.sha 2> /dev/null || true)
if [ "$published" = "$head" ]; then
    echo "The nightly is already $branch at $head" >&2
    echo "dispatch=false"
    exit 0
fi

export NIGHTLY_TITLE="release-binaries nightly $head"
runs=$(gh run list --repo "$repo" --workflow release-binaries.yml --branch "$branch" \
    --event workflow_dispatch --limit 100 --json displayTitle,status,conclusion \
    --jq '[.[] | select(.displayTitle == env.NIGHTLY_TITLE)
                | select(.status != "completed" or .conclusion != "cancelled")] | length')
if [ "$runs" -gt 0 ]; then
    echo "A nightly run of $head is already queued, running or finished" >&2
    echo "dispatch=false"
    exit 0
fi

echo "$branch moved to $head since the last nightly" >&2
echo "dispatch=true"
