# 0001. The changes are one commit stack, on a release branch and on main

Status: Accepted

## Context

weaselway builds nixpkgs' Mesa with its `src` replaced (weaselway 0014), so
the source has to be a Mesa release that this package definition can build,
plus the WSL changes.
Upstream `main` moves on between releases and changes internal interfaces
the stack touches, such as the EGL loader callbacks and the DRI screen's
loader fields. The changes are also meant to go upstream one day, which needs
them on `main`.

## Decision

- Every change is a commit in this repository, not a patch file in weaselway.
- For each Mesa release weaselway builds, a `mesa-X.Y.Z-wsl` branch carries
  the stack on the upstream tag. weaselway's `mesa-src` input follows that
  branch (weaselway 0015). The release can be newer than nixpkgs' Mesa: the
  image builds 26.2.8 with the package definition of nixpkgs' 26.1.8.
- `main` carries the same stack on upstream `main`, rebased when upstream
  moves, and leads: every change ends up on `main`. A change may be
  committed on a release branch first. `weaselway-sync.py` then picks it to
  `main` and from there to the other release branches that
  `wsl-backports.json` lists (see WEASELWAY.md).
- When a rebase of `main` drops one of our commits because upstream has the
  same fix, `wsl-backports.json` records the upstream commit that replaced
  it. A release branch whose tag lacks that commit keeps our version, or
  gets upstream's. The same file lists upstream fixes the release branches
  need before an upstream release brings them.
- A new patch release gets its branch by rebasing the previous one with
  `git rebase --onto`, which keeps the conflict resolutions made for that
  series. A new minor release gets its stack from `main`.
- The flake and `weaselway-build.sh` on `main` are a compile check only (see
  WEASELWAY.md). What ships is built by weaselway.
- A rebase rewrites the hashes, so these records and `weaselway-sync.py`
  name commits by subject.

## Consequences

- Each new release branch means rebasing the stack onto an older tree. Where
  upstream changed an interface in between, the two copies of a commit
  differ. `git range-diff` between the release branch and `main` shows which
  commits differ and how.
- Old release branches stay in place, so a locked weaselway release can still
  fetch its revision.
- A commit whose subject differs between two branches counts as two
  commits, and `sync` picks it again. Keep subjects the same everywhere.
- `sync` only appends to a release branch, so pushing it needs no force.
