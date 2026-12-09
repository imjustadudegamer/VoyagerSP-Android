#!/usr/bin/env bash
# Create an isolated git worktree for an agent, plus the ignored files a fresh
# worktree does not get from git (prebuilt libs, local.properties).
#
# Usage: tools/agent-worktree.sh <agent-name> [base-ref]
#   base-ref defaults to HEAD.
#
# Work happens in ../wt-<agent-name> on branch agent/<agent-name>.
# When the agent reports done: review the branch, then
#   git merge --no-ff agent/<agent-name>
#
# HARD RULE for every agent working in a worktree: NEVER use adb (no install,
# no logcat, no shell, no screenshots). Device testing is the lead's job.
#
# NOTE: a fresh worktree lacks every .gitignore'd dependency. For this project
# that is app/src/main/cpp/ffmpeg/lib{32,64} and app/libs/<abi>/*.so; without
# them the APK fails to link (libavformat.a missing). They are copied here.
set -euo pipefail

name="${1:?usage: tools/agent-worktree.sh <agent-name> [base-ref]}"
base="${2:-HEAD}"

repo="$(git rev-parse --show-toplevel)"
wt="$(dirname "$repo")/wt-$name"
branch="agent/$name"

[ -e "$wt" ] && { echo "worktree already exists: $wt" >&2; exit 1; }
git -C "$repo" rev-parse --verify "$branch" >/dev/null 2>&1 && { echo "branch $branch already exists" >&2; exit 1; }

git -C "$repo" worktree add "$wt" -b "$branch" "$base"

mkdir -p "$wt/app/libs"
cp -a "$repo/app/libs/." "$wt/app/libs/" 2>/dev/null || true
mkdir -p "$wt/app/src/main/cpp/ffmpeg"
for d in lib lib64; do
	[ -d "$repo/app/src/main/cpp/ffmpeg/$d" ] && cp -a "$repo/app/src/main/cpp/ffmpeg/$d" "$wt/app/src/main/cpp/ffmpeg/"
done
[ -f "$repo/local.properties" ] && cp "$repo/local.properties" "$wt/local.properties"

cat <<EOF
worktree : $wt
branch   : $branch (base $base)

Tell the agent to work ONLY in $wt.
Build:    (cd $wt && ./gradlew :app:assembleDebug)
Merge:    git -C "$repo" merge --no-ff $branch
Cleanup:  git -C "$repo" worktree remove $wt && git -C "$repo" branch -d $branch
EOF
