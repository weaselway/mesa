---
name: weaselway-sync
description: Keep the weaselway Mesa fork's release branches (mesa-X.Y.Z-wsl) in step with main using weaselway-sync.py. Use after committing a fix on main or a release branch, when a sync stops on a cherry-pick conflict, after rebasing main onto upstream, when backporting an upstream commit, or when upstream releases a new Mesa version.
---

# weaselway-sync

This skill covers the weaselway Mesa fork (github.com/weaselway/mesa). The
fork has a `main` branch with our commits on upstream main, plus release
branches named `mesa-X.Y.Z-wsl` with the same commits on an upstream tag.
`main` leads. `weaselway-sync.py` copies commits between the branches, and
`wsl-backports.json` on `main` lists the tracked branches and the exceptions.
Both files exist only on `main`.

`python3 weaselway-sync.py --help` explains the workflow. WEASELWAY.md and
`wsl-adr/0001-patch-stack-on-release-branches-and-main.md` record why it
works this way.

## Running the script

Run it from any worktree of the mesa repository. If `main` is checked out
somewhere, use the copy there; otherwise run main's copy from stdin:

```sh
python3 weaselway-sync.py status
git show main:weaselway-sync.py | python3 - status
```

Exit status 0 means done. Status 1 is an error, and status 2 means the script
stopped for you. Both print the next steps under the error; follow them
instead of guessing.

## Rules

- Commit only when the user asked for the change, and never push without
  their go-ahead. The script never pushes. When you report, list the pushes
  that are waiting: `main` usually needs `--force-with-lease` after an
  upstream rebase, while release branches only gain commits and need no force.
- Every commit must be signed. The script refuses to commit unless
  `commit.gpgsign` is true. `--allow-unsigned` exists for tests only.
- Change `wsl-backports.json` only through the subcommands (`backport`,
  `replace`, `skip`, `remove`, `track`, `untrack`). They validate the input
  and commit the file on `main`.
- Keep a commit's subject the same on every branch. The script matches
  commits by subject, so a reworded commit gets picked a second time.
- Do not delete or rewrite an old release branch. Locked weaselway releases
  fetch their revision from it.

## Fixing a bug

1. Commit the fix on the branch you tested it on.
2. Run `status` to see what `sync` would pick, and check the list makes sense.
3. Run `sync`.
4. Compile-check every branch that received commits (see "Checking the
   result").

## Resolving a conflict

When `sync` stops with status 2, it names the branch, the worktree, the
commit, and the conflicting files.

1. Go to the named worktree. Find the files with
   `git diff --name-only --diff-filter=U`.
2. Check files that rerere (git's store of earlier conflict resolutions)
   already resolved. They show no conflict markers but are still listed as
   unmerged. Read the result; do not assume it is right.
3. Resolve the remaining conflicts. Compare with the same commit on `main`
   or another release branch (`git log --format='%h %s' --grep='<subject>' --fixed-strings <branch>`)
   so the result does the same thing in the older code. Upstream often moved
   or renamed the code in between; keep upstream's side and re-apply only
   our change.
4. Run `git add` on the files, then `python3 weaselway-sync.py continue`.
   It commits the pick and goes on with the sync.

If the commit does not belong on that branch, run
`git -C <worktree> cherry-pick --abort`, then
`weaselway-sync.py skip <branch> <commit> --why '<reason>'`, then `sync`.

If a pick comes out empty, the script has already dropped it. The branch has
that change under another subject. Record it with `replace` if it is an
upstream commit that replaced ours, or with `skip` otherwise. Then run `sync`.

## Rebasing main onto upstream

1. Fetch upstream: `git fetch upstream`.
2. Create a local backup branch of `main` (keep it local; do not push backup
   branches).
3. Run `git rebase upstream/main` on `main`.
4. Whenever the rebase drops one of our commits because upstream has the
   same fix, or a conflict shows that upstream made the same change, skip our
   commit and record it:
   `weaselway-sync.py replace '<our subject>' <upstream sha>`.
   Release branches whose tag lacks the upstream fix then keep our version.
5. Compare the commit subjects before and after the rebase to catch commits
   git dropped silently.
6. Compile-check `main`.

## Backporting an upstream fix

`weaselway-sync.py backport <upstream sha> --why '<reason>'`, then `sync`.
A branch whose tag already contains the commit is left alone. `status` says
when an entry can be removed because every tracked tag contains it.

## A new upstream release

For a patch release (26.2.8 to 26.2.9), rebase the previous branch so its
conflict resolutions carry over:

```sh
git branch mesa-26.2.9-wsl mesa-26.2.8-wsl
git rebase --onto mesa-26.2.9 mesa-26.2.8 mesa-26.2.9-wsl
python3 weaselway-sync.py untrack mesa-26.2.8-wsl
python3 weaselway-sync.py track mesa-26.2.9-wsl
python3 weaselway-sync.py sync
```

If the new tag contains one of our fixes, the rebase drops our commit or
stops on it; skip it with `git rebase --skip`. Commits that apply cleanly can
still be wrong: our fix can apply on top of upstream's version of the same
fix and break the build. Compare the subject lists before and after, and
compile-check.

For a minor release (27.0.0), create `mesa-27.0.0-wsl` on the tag, `track`
it and run `sync`. The commits come from `main`, whose `VERSION` is the
closest.

Then update the branch name in WEASELWAY.md and in wsl-adr 0001.

## Checking the result

- `status` must report every branch as up to date.
- Every new commit must have a signature: `git cat-file -p <commit>` shows a
  `gpgsig` header.
- Compile-check each changed branch. The local machine is aarch64, which is
  fine for a compile check:

  ```sh
  HOME=/tmp/h nix develop 'git+file://<repo>?ref=main' -c bash -c '
    meson setup /tmp/mesa-X-check <worktree> --buildtype=release -Dglvnd=enabled \
      -Dplatforms=x11,wayland -Degl-native-platform=surfaceless \
      -Dgallium-drivers=softpipe,d3d12 -Dvulkan-drivers=microsoft-experimental \
      -Dllvm=disabled -Dgallium-d3d12-graphics=enabled -Dgallium-d3d12-video=enabled \
      -Dgallium-va=enabled -Dvideo-codecs=all -Dgallium-rusticl=false -Dteflon=false -Dtools=
    ninja -C /tmp/mesa-X-check'
  ```

  A full build takes about 10 minutes, so run it in the background.

After the user approves the push, update the pins in the weaselway
repository as its AGENTS.md describes: `nix/overlay.nix`, `MESA_REV` in
`distro/install.py`, the docs, and a changelog entry.

## Changing the script

Run `python3 weaselway-sync-test.py`, `python3 -m doctest weaselway-sync.py`
and `mypy --strict weaselway-sync.py weaselway-sync-test.py`. In the agent
sandbox, run mypy as `UV_TOOL_DIR=/tmp/uvtools uvx mypy --strict ...`.
