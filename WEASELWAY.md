# Building mesa for weaselway (Nix)

A compile check for this fork, using the dev shell in [flake.nix](flake.nix)
(nixpkgs `nixos-26.05`). Nothing is installed. What ships is built by the
[weaselway](https://github.com/weaselway/weaselway) flake, from a release
branch (now `mesa-26.2.8-wsl`), with nixpkgs' Mesa package definition.

```sh
./weaselway-build.sh
```

This enters `nix develop` on its own, configures `build/nix` on the first run,
and then runs `meson compile`. Later runs only compile; meson reconfigures by
itself when a `meson.build` changes.

- `RECONFIGURE=1 ./weaselway-build.sh` re-applies the flags to an existing
  build dir, for example after editing them.
- `BUILDTYPE=debugoptimized RECONFIGURE=1 ./weaselway-build.sh` switches the
  build type (the default is `release`).
- `rm -rf build/nix` starts from scratch.

## Flags

The list lives in [weaselway-build.sh](weaselway-build.sh).

| Flag | Why |
|---|---|
| `-Dgallium-drivers=softpipe,d3d12` | d3d12 is the WSL GPU driver; softpipe is the fallback |
| `-Dvulkan-drivers=swrast,microsoft-experimental` | dzn (Vulkan on D3D12) plus lavapipe |
| `-Dgallium-d3d12-graphics=enabled`, `-Dgallium-d3d12-video=enabled` | d3d12 GL and VA-API |
| `-Dplatforms=x11,wayland`, `-Degl-native-platform=surfaceless` | as shipped |
| `-Dglvnd=enabled` | the distro uses libglvnd |
| `-Dshader-cache=enabled` | as shipped |

## What comes out

- `build/nix/src/gallium/targets/dri/libgallium-*.so`: the d3d12 gallium driver
- `build/nix/src/gallium/targets/dri/d3d12_drv_video.so`: VA-API
- `build/nix/src/microsoft/vulkan/libvulkan_dzn.so`: dzn

## Notes

- The dev shell takes its dependencies from nixpkgs' own mesa
  (`inputsFrom = [ pkgs.mesa ]`, 26.1.x). The fork's `main` is 27.0-devel. If
  `main` starts needing something newer, add it to `packages` in the flake.
- meson picks the newest `python3.X` on `PATH`, so a python from your user
  profile would win over the shell's python 3.13 and its mako/yaml. The shell
  therefore provides its own python 3.14 with those modules. If meson reports
  a missing python module, check which `Program python3.X found` it chose.
- On an aarch64 host this builds for arm64. The d3d12 code is
  architecture-independent, so the compile check still holds.
- The decisions behind the changes are recorded in [wsl-adr](wsl-adr/README.md).

## Release branches

The weaselway image builds a `mesa-X.Y.Z-wsl` release branch, not `main`:
`mesa-26.2.8-wsl` for nixpkgs' Mesa up to 26.2, `mesa-26.3.3-wsl` for 26.3.
`main` leads: every change ends up there, and
[weaselway-sync.py](weaselway-sync.py) copies it to the release branches
that [wsl-backports.json](wsl-backports.json) lists.

Commit a fix on whichever of these branches you work on, then run:

```sh
python3 weaselway-sync.py status   # shows what sync would pick
python3 weaselway-sync.py sync
```

`sync` cherry-picks the commits that only a release branch has to `main`,
then `main`'s commits to each release branch. It takes each commit from the
closest branch that has it, so a fix made on 26.3 reaches 26.2 from the 26.3
commit. Commits that touch only files of `main` (`wsl-adr/`, this file, the
flake, `.skills/`, the `weaselway-*` scripts and
`.github/workflows/weaselway-*`) stay on `main`. Branches that are not
checked out get a worktree in `.git/weaselway-sync/`. Nothing is pushed.
The script exists only on `main`; from another checkout, run it as
`git show main:weaselway-sync.py | python3 - sync`.

Commits are matched by subject, so keep a commit's subject the same on every
branch. A commit with a changed subject counts as a new one.

If a cherry-pick conflicts, `sync` stops and names the worktree. Resolve the
conflict there, `git add` the files and run
`python3 weaselway-sync.py continue`. If the commit does not belong on that
branch, abort the cherry-pick and record it with `skip`; the error message
lists the commands.

`wsl-backports.json` also lists the upstream commits the release branches
need. Change it with these subcommands; each one commits the file on `main`:

- `backport <sha> --why ...` gives the release branches a commit from
  upstream main. A branch whose tag already contains it is left alone.
- `replace '<our subject>' <sha>` records that an upstream commit replaced
  one of ours. Use it when a rebase of `main` drops our commit because
  upstream has the same fix. A release branch keeps our version, or gets
  upstream's if it has neither.
- `skip <branch> <commit> --why ...` keeps a commit off one branch.
- `remove`, `track` and `untrack` edit the entries and the branch list.
  `status` says when an entry can go because every tracked tag contains it.

For a new upstream patch release, rebase the previous branch, so the conflict
resolutions made for that series carry over:

```sh
git branch mesa-26.2.9-wsl mesa-26.2.8-wsl
git rebase --onto mesa-26.2.9 mesa-26.2.8 mesa-26.2.9-wsl
python3 weaselway-sync.py untrack mesa-26.2.8-wsl
python3 weaselway-sync.py track mesa-26.2.9-wsl
```

If the new tag already contains one of our fixes, the rebase drops our commit
or stops on it; skip it with `git rebase --skip`. For a new minor release, create the
branch on the tag, `track` it and run `sync`; it picks from `main`, whose
`VERSION` is the closest. Old branches stay on GitHub, so a locked weaselway
revision can still be fetched.

`python3 weaselway-sync.py --help` explains the workflow, and
[.skills/weaselway-sync](.skills/weaselway-sync/SKILL.md) is a skill for
agents that use the script. `python3 weaselway-sync-test.py` tests the script
on a scratch repository.

## Daily update

The workflow [weaselway-update.yml](.github/workflows/weaselway-update.yml)
runs [weaselway-update.sh](weaselway-update.sh) each day, once for `main` and
once for each branch that `wsl-backports.json` tracks. Each target is its own
job, and a conflict or compile error fails that job.

- **`main`:** the script rebases `main` onto upstream main in a worktree and
  compiles it with `weaselway-build.sh`. It never pushes `main`, so a green
  job only says that a rebase would work today. Rebase `main` yourself.
- **A release branch:** if upstream has a newer patch release of the branch's
  series, the script creates the new branch with the `rebase --onto` steps
  above, for example `mesa-26.2.9-wsl` from `mesa-26.2.8-wsl`, compiles it
  and pushes it. It never changes an existing branch. If the new branch is
  on GitHub already, the job does nothing.

The bot cannot sign, so the commits on a branch it pushes are unsigned. The
job summary lists our commits that a rebase dropped because upstream has the
same change; record those with `replace`. The bot does not commit to `main`,
so adopting a new branch stays manual: fetch it, `untrack` the old branch,
`track` the new one, run `sync`, and update the pins in weaselway.

Run the script locally the same way, for example
`./weaselway-update.sh mesa-26.2.8-wsl`. Without `--push` it pushes
nothing, and `NO_BUILD=1` skips the compile. After a conflict or compile
error, the worktree stays in `.git/weaselway-update/<target>`.
