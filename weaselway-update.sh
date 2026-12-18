#!/usr/bin/env bash
# Checks that the weaselway commits still apply to upstream Mesa and compile.
# The daily workflow .github/workflows/weaselway-update.yml runs it once per
# target; see WEASELWAY.md, "Daily update".
#
#   ./weaselway-update.sh main
#       Rebases main onto upstream main in a worktree and compiles it.
#       main is never pushed.
#   ./weaselway-update.sh mesa-26.2.8-wsl [--push]
#       If upstream has a newer patch release of the series (mesa-26.2.9),
#       creates mesa-26.2.9-wsl by rebasing the branch onto it and compiles
#       it. With --push, pushes the new branch to origin. Does nothing if
#       there is no newer release or origin has the new branch already.
#
# Needs the remotes origin (the fork) and upstream (added if missing). A
# conflict or compile error ends the script with a non-zero status and leaves
# the worktree in .git/weaselway-update/ for inspection. NO_BUILD=1 skips the
# compile.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TARGET="${1:?usage: weaselway-update.sh main|mesa-X.Y.Z-wsl [--push]}"
PUSH="${2:-}"
SUMMARY="${GITHUB_STEP_SUMMARY:-/dev/null}"

git() { command git -C "${REPO}" "$@"; }

git remote get-url upstream > /dev/null 2>&1 \
    || git remote add upstream https://gitlab.freedesktop.org/mesa/mesa.git

WORKTREE="$(git rev-parse --absolute-git-dir)/weaselway-update/${TARGET}"
if [ -e "${WORKTREE}" ]; then
    git worktree remove --force "${WORKTREE}"
fi

# Subjects of our commits in <range>, sorted for comm.
subjects() { git log --format=%s "$1" | sort; }

# Lists our commits that the rebase dropped, because upstream has them.
report_dropped() {
    local dropped
    dropped="$(comm -23 <(subjects "$1") <(subjects "$2"))"
    if [ -n "${dropped}" ]; then
        printf 'Dropped by the rebase, upstream has the same change:\n%s\n' "${dropped}"
        printf '**%s**: dropped by the rebase, upstream has the same change:\n\n%s\n\n' \
            "${TARGET}" "$(sed 's/^/- /' <<< "${dropped}")" >> "${SUMMARY}"
    fi
}

BUILT=compiled
[ -z "${NO_BUILD:-}" ] || BUILT="compile skipped (NO_BUILD)"
compile() {
    if [ -n "${NO_BUILD:-}" ]; then
        return
    fi
    # Release branches have no flake or build script: use main's.
    cp -n "${REPO}/weaselway-build.sh" "${WORKTREE}/"
    nix develop "${REPO}" -c bash "${WORKTREE}/weaselway-build.sh"
}

if [ "${TARGET}" = main ]; then
    git fetch -q origin main
    git fetch -q upstream main
    base="$(git merge-base origin/main upstream/main)"
    git worktree add -q --detach "${WORKTREE}" origin/main
    command git -C "${WORKTREE}" rebase -q --no-gpg-sign upstream/main
    report_dropped "${base}..origin/main" "upstream/main..$(command git -C "${WORKTREE}" rev-parse HEAD)"
    compile
    echo "main: rebased onto upstream $(git rev-parse --short upstream/main), ${BUILT}; not pushed"
    printf '**main**: rebased onto upstream %s, %s; not pushed.\n\n' \
        "$(git rev-parse --short upstream/main)" "${BUILT}" >> "${SUMMARY}"
    git worktree remove --force "${WORKTREE}"
    exit 0
fi

# A release branch, mesa-X.Y.Z-wsl on the upstream tag mesa-X.Y.Z.
current="${TARGET%-wsl}"
series="${current%.*}"
if [[ ! "${TARGET}" =~ ^mesa-[0-9]+\.[0-9]+\.[0-9]+-wsl$ ]]; then
    echo "error: ${TARGET} is not main or a branch named mesa-X.Y.Z-wsl" >&2
    exit 1
fi
git fetch -q upstream "+refs/tags/${series}.*:refs/tags/${series}.*"
latest="$(git tag -l "${series}.*" | grep -E "^${series//./\\.}\.[0-9]+$" | sort -V | tail -n 1)"
if [ "$(printf '%s\n%s\n' "${current}" "${latest}" | sort -V | tail -n 1)" = "${current}" ]; then
    echo "${TARGET}: ${current} is the newest release of its series"
    printf '**%s**: %s is the newest release.\n\n' "${TARGET}" "${current}" >> "${SUMMARY}"
    exit 0
fi
new="${latest}-wsl"
if git ls-remote --exit-code --heads origin "${new}" > /dev/null; then
    echo "${TARGET}: origin has ${new} already"
    printf '**%s**: origin has %s already.\n\n' "${TARGET}" "${new}" >> "${SUMMARY}"
    exit 0
fi

git fetch -q origin "${TARGET}"
git worktree add -q --detach "${WORKTREE}" "origin/${TARGET}"
command git -C "${WORKTREE}" rebase -q --onto "${latest}" "${current}"
head="$(command git -C "${WORKTREE}" rev-parse HEAD)"
report_dropped "${current}..origin/${TARGET}" "${latest}..${head}"
compile
if [ "${PUSH}" = --push ]; then
    git push -q origin "${head}:refs/heads/${new}"
    result="${BUILT}, pushed"
else
    result="${BUILT}, not pushed (no --push)"
fi
echo "${new}: ${TARGET} rebased onto ${latest}, ${result} (${head:0:11})"
printf '**%s**: rebased onto %s as %s, %s (%s).\n\n' "${TARGET}" "${latest}" "${new}" "${result}" "${head:0:11}" >> "${SUMMARY}"
git worktree remove --force "${WORKTREE}"
