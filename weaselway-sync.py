#!/usr/bin/env python3
"""Keeps the mesa-X.Y.Z-wsl release branches in step with main.

main leads: every WSL commit ends up on main, and each tracked release branch
carries the same commits on its upstream tag. wsl-backports.json on main
lists the tracked branches, upstream commits the branches need, and commits
a branch must not get. See WEASELWAY.md.

How sync works:
  1. Commits that only a release branch has are picked to main.
  2. Each release branch gets the upstream commits listed in
     wsl-backports.json that its tag lacks (with -x), then main's commits.
     A commit is taken from the branch closest in version that has it, so
     a fix made on 26.3 reaches 26.2 from the 26.3 commit.
  Commits touching only main's files (wsl-adr/, WEASELWAY.md, flake.*,
  weaselway-*, .skills/, wsl-backports.json, .github/workflows/weaselway-*)
  stay on main. Commits are
  matched by subject: one already on a branch is skipped, so running sync
  again is always safe. Branches not checked out get a worktree in
  .git/weaselway-sync/<branch>. Nothing is ever pushed.

Fixing a bug:
  Commit the fix on the branch you work on (main or a release branch), then:
    weaselway-sync.py status    shows what would be picked
    weaselway-sync.py sync

When a cherry-pick conflicts:
  sync stops with exit status 2 and names the worktree and the files.
  Resolve the conflicts there, `git add` the files, then run
    weaselway-sync.py continue
  If the commit does not belong on that branch, abort the cherry-pick and
    weaselway-sync.py skip <branch> <commit> --why '<reason>'
  If the pick comes out empty, the branch has the change under another
  subject: record it with `skip`, or with `replace` if upstream's commit
  replaced ours.

After rebasing main onto upstream:
  If the rebase dropped one of our commits because upstream has the same
  fix, record it so release branches whose tag lacks the fix keep ours:
    weaselway-sync.py replace '<our subject>' <upstream sha>

Wanting an upstream fix before upstream releases it:
    weaselway-sync.py backport <upstream sha> --why '<reason>'

A new upstream patch release (26.2.8 -> 26.2.9):
    git branch mesa-26.2.9-wsl mesa-26.2.8-wsl
    git rebase --onto mesa-26.2.9 mesa-26.2.8 mesa-26.2.9-wsl
    weaselway-sync.py untrack mesa-26.2.8-wsl
    weaselway-sync.py track mesa-26.2.9-wsl
    weaselway-sync.py sync
  Rebasing the old branch keeps the conflict resolutions of that series.

A new upstream minor release (27.0.0):
    git branch mesa-27.0.0-wsl mesa-27.0.0
    weaselway-sync.py track mesa-27.0.0-wsl
    weaselway-sync.py sync
  main's VERSION is closest, so the commits come from main.

Exit status: 0 done, 1 error (read the hint), 2 stopped for a human or an
agent (follow the printed steps).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

DATA_FILE = "wsl-backports.json"
# Paths that exist on main only. A commit touching nothing else is not picked.
MAIN_ONLY = (
    "wsl-adr/",
    "WEASELWAY.md",
    "flake.nix",
    "flake.lock",
    "weaselway-",
    ".skills/",
    ".github/workflows/weaselway-",
    DATA_FILE,
)
RELEASE_RE = re.compile(r"^mesa-(\d+)\.(\d+)\.(\d+)-wsl$")
PICKED_RE = re.compile(r"\(cherry picked from commit ([0-9a-f]{7,40})\)")

# How to call this script again, for the hints. Set in main().
CMD = "python3 weaselway-sync.py"


class SyncError(Exception):
    """An error with hints on how to proceed. Exit status 1."""

    def __init__(self, message: str, hints: list[str] | None = None) -> None:
        super().__init__(message)
        self.hints = hints or []


class Stopped(SyncError):
    """A cherry-pick needs a human or an agent. Exit status 2."""


# --- git ---------------------------------------------------------------------


def run(
    args: list[str],
    cwd: Path,
    *,
    check: bool = True,
    input: str | None = None,
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    full_env = None if env is None else {**os.environ, **env}
    r = subprocess.run(
        ["git", *args], cwd=cwd, text=True, capture_output=True, input=input, env=full_env
    )
    if check and r.returncode != 0:
        raise SyncError(f"`git {shlex.join(args)}` failed in {cwd}:\n{r.stderr.strip()}")
    return r


def out(args: list[str], cwd: Path, **kwargs: Any) -> str:
    return run(args, cwd, **kwargs).stdout.strip()


@dataclass(frozen=True)
class Commit:
    sha: str
    subject: str
    body: str

    def picked_from(self) -> list[str]:
        return PICKED_RE.findall(self.body)


def log(cwd: Path, rng: str) -> list[Commit]:
    """The non-merge commits in rng, oldest first."""
    text = run(["log", "--reverse", "--no-merges", "--format=%H%x1f%s%x1f%B%x1e", rng], cwd).stdout
    commits = []
    for rec in text.split("\x1e"):
        rec = rec.strip("\n")
        if rec:
            sha, subject, body = rec.split("\x1f", 2)
            commits.append(Commit(sha, subject, body))
    return commits


def has_pick(picked: set[str], sha: str) -> bool:
    """Whether a `cherry picked from` line names sha, allowing short hashes.

    >>> has_pick({"0123456789abcdef"}, "0123456789")
    True
    >>> has_pick({"0123456"}, "0123456789abcdef")
    True
    >>> has_pick({"0123456"}, "1123456789")
    False
    """
    return any(p.startswith(sha) or sha.startswith(p) for p in picked)


def release_version(name: str) -> tuple[int, int, int] | None:
    """
    >>> release_version("mesa-26.2.8-wsl")
    (26, 2, 8)
    >>> release_version("main") is None
    True
    """
    m = RELEASE_RE.match(name)
    return (int(m[1]), int(m[2]), int(m[3])) if m else None


def distance(a: tuple[int, int, int], b: tuple[int, int, int]) -> tuple[int, ...]:
    """How far apart two releases are; a fix is picked from the closest one.

    >>> distance((26, 2, 8), (26, 3, 1)) < distance((26, 2, 8), (27, 0, 0))
    True
    """
    return tuple(abs(x - y) for x, y in zip(a, b))


class Repo:
    def __init__(self, cwd: Path, main: str, upstream: str, allow_unsigned: bool) -> None:
        r = run(["rev-parse", "--show-toplevel"], cwd, check=False)
        if r.returncode != 0:
            raise SyncError(f"{cwd} is not a git repository.", ["Run this inside the mesa repository, or pass -C <path>."])
        self.cwd = Path(r.stdout.strip())
        self.common = Path(out(["rev-parse", "--path-format=absolute", "--git-common-dir"], self.cwd))
        self.main = main
        self.upstream = upstream
        self.allow_unsigned = allow_unsigned
        self.sign = out(["config", "--bool", "--default", "false", "commit.gpgsign"], self.cwd) == "true"
        if not self.verify(main):
            raise SyncError(f"Branch {main} does not exist.", ["Pass the leading branch with --main."])
        if not self.verify(upstream):
            raise SyncError(
                f"{upstream} does not exist.",
                ["Fetch it with `git fetch upstream`, or pass another ref with --upstream-ref."],
            )

    def verify(self, rev: str) -> str | None:
        r = run(["rev-parse", "-q", "--verify", f"{rev}^{{commit}}"], self.cwd, check=False)
        return r.stdout.strip() if r.returncode == 0 else None

    def merge_base(self, a: str, b: str) -> str:
        return out(["merge-base", a, b], self.cwd)

    def is_ancestor(self, a: str, b: str) -> bool:
        return run(["merge-base", "--is-ancestor", a, b], self.cwd, check=False).returncode == 0

    def commit(self, rev: str) -> Commit:
        sha = self.verify(rev)
        if not sha:
            raise SyncError(
                f"{rev} is not a commit in this repository.",
                ["If it is an upstream commit, fetch it first: git fetch upstream"],
            )
        subject, body = out(["log", "-1", "--format=%s%x1f%B", sha], self.cwd).split("\x1f", 1)
        return Commit(sha, subject, body)

    def main_only(self, c: Commit) -> bool:
        files = out(["diff-tree", "--no-commit-id", "--name-only", "-r", "--root", c.sha], self.cwd).splitlines()
        return bool(files) and all(f.startswith(MAIN_ONLY) for f in files)

    def worktrees(self) -> dict[str, Path]:
        """Checked-out branches and their worktree paths."""
        result: dict[str, Path] = {}
        path: Path | None = None
        for line in out(["worktree", "list", "--porcelain"], self.cwd).splitlines():
            if line.startswith("worktree "):
                path = Path(line[len("worktree ") :])
            elif line.startswith("branch refs/heads/") and path and path.exists():
                result[line[len("branch refs/heads/") :]] = path
        return result

    def require_signing(self) -> None:
        if not self.sign and not self.allow_unsigned:
            raise SyncError(
                "commit.gpgsign is not set, so the new commits would be unsigned.",
                ["Every commit in this fork is signed. Set it up, for example:",
                 "  git config commit.gpgsign true"],
            )


# --- wsl-backports.json --------------------------------------------------------


@dataclass
class Entry:
    """An upstream commit the release branches need."""

    sha: str
    subject: str
    why: str = ""
    replaces: str = ""  # subject of our commit that this upstream commit replaced


@dataclass
class Skip:
    """A commit that a branch must not get."""

    branch: str
    subject: str
    why: str


@dataclass
class Data:
    branches: list[str] = field(default_factory=list)
    upstream: list[Entry] = field(default_factory=list)
    skip: list[Skip] = field(default_factory=list)

    def skipped(self, branch: str) -> set[str]:
        return {s.subject for s in self.skip if s.branch == branch}

    def replaced(self) -> set[str]:
        return {e.replaces for e in self.upstream if e.replaces}

    def dump(self) -> str:
        def entry(e: Entry) -> dict[str, str]:
            d = {"sha": e.sha, "subject": e.subject}
            if e.why:
                d["why"] = e.why
            if e.replaces:
                d["replaces"] = e.replaces
            return d

        raw = {
            "branches": self.branches,
            "upstream": [entry(e) for e in self.upstream],
            "skip": [{"branch": s.branch, "subject": s.subject, "why": s.why} for s in self.skip],
        }
        return json.dumps(raw, indent=2, ensure_ascii=False) + "\n"


def parse_data(text: str) -> Data:
    def bad(what: str) -> SyncError:
        return SyncError(f"{DATA_FILE}: {what}", ["Fix the file on main and commit it, then run the command again."])

    try:
        raw = json.loads(text)
    except json.JSONDecodeError as e:
        raise bad(f"not valid JSON ({e})") from e
    if not isinstance(raw, dict):
        raise bad("the top level must be an object")

    def strings(obj: Any, where: str, required: tuple[str, ...], optional: tuple[str, ...] = ()) -> dict[str, str]:
        if not isinstance(obj, dict):
            raise bad(f"{where} must be an object")
        unknown = set(obj) - set(required) - set(optional)
        if unknown:
            raise bad(f"{where} has unknown keys {sorted(unknown)}")
        for k in required:
            if not isinstance(obj.get(k), str) or not obj[k]:
                raise bad(f"{where} needs a non-empty string {k!r}")
        for k in optional:
            if k in obj and not isinstance(obj[k], str):
                raise bad(f"{where}: {k!r} must be a string")
        return {k: str(v) for k, v in obj.items()}

    branches = raw.get("branches", [])
    if not isinstance(branches, list) or not all(isinstance(b, str) for b in branches):
        raise bad("'branches' must be a list of branch names")
    upstream = []
    for i, obj in enumerate(raw.get("upstream", [])):
        d = strings(obj, f"upstream[{i}]", ("sha", "subject"), ("why", "replaces"))
        upstream.append(Entry(d["sha"], d["subject"], d.get("why", ""), d.get("replaces", "")))
    skip = []
    for i, obj in enumerate(raw.get("skip", [])):
        d = strings(obj, f"skip[{i}]", ("branch", "subject", "why"))
        skip.append(Skip(d["branch"], d["subject"], d["why"]))
    return Data([str(b) for b in branches], upstream, skip)


def load_data(repo: Repo) -> Data:
    r = run(["show", f"{repo.main}:{DATA_FILE}"], repo.cwd, check=False)
    return parse_data(r.stdout) if r.returncode == 0 else Data()


def save_data(repo: Repo, data: Data, message: str) -> None:
    """Commits the new wsl-backports.json on main, without checking main out."""
    repo.require_signing()
    text = data.dump()
    wt = repo.worktrees().get(repo.main)
    if wt:
        if run(["diff", "--quiet", "HEAD", "--", DATA_FILE], wt, check=False).returncode != 0:
            raise SyncError(
                f"{wt / DATA_FILE} has uncommitted changes.",
                ["Commit or discard them, then run the command again."],
            )
        (wt / DATA_FILE).write_text(text)
        run(["add", DATA_FILE], wt)
        run(["commit", "-q", "-m", message, "--", DATA_FILE], wt)
    else:
        old = repo.verify(repo.main)
        assert old
        with tempfile.TemporaryDirectory() as d:
            env = {"GIT_INDEX_FILE": str(Path(d) / "index")}
            run(["read-tree", old], repo.cwd, env=env)
            blob = out(["hash-object", "-w", "--stdin"], repo.cwd, input=text)
            run(["update-index", "--add", "--cacheinfo", f"100644,{blob},{DATA_FILE}"], repo.cwd, env=env)
            tree = out(["write-tree"], repo.cwd, env=env)
        new = out(["commit-tree", *(["-S"] if repo.sign else []), tree, "-p", old, "-m", message], repo.cwd)
        run(["update-ref", f"refs/heads/{repo.main}", new, old], repo.cwd)
    print(f"Committed on {repo.main}: {message}")


# --- planning ------------------------------------------------------------------


@dataclass
class Branch:
    name: str
    tag: str
    version: tuple[int, int, int]
    own: list[Commit]  # our commits: tag..branch
    tag_subjects: set[str]  # upstream commits in the tag since it left upstream main
    tag_picked: set[str]

    @property
    def subjects(self) -> set[str]:
        return self.tag_subjects | {c.subject for c in self.own}

    @property
    def picked(self) -> set[str]:
        return self.tag_picked | {p for c in self.own for p in c.picked_from()}

    def in_tag(self, e: Entry) -> bool:
        return has_pick(self.tag_picked, e.sha) or e.subject in self.tag_subjects


def branch_info(repo: Repo, name: str) -> Branch:
    version = release_version(name)
    if not version:
        raise SyncError(f"{name} is not a release branch name.", ["Release branches are named mesa-X.Y.Z-wsl."])
    if not repo.verify(name):
        raise SyncError(
            f"Branch {name} does not exist.",
            [f"Fetch it (git fetch origin {name}:{name}), or stop tracking it: {CMD} untrack {name}"],
        )
    tag = f"mesa-{version[0]}.{version[1]}.{version[2]}"
    if not repo.verify(f"refs/tags/{tag}"):
        raise SyncError(f"Tag {tag} for {name} does not exist.", ["Fetch the tags: git fetch upstream --tags"])
    if not repo.is_ancestor(tag, name):
        raise SyncError(f"{name} is not based on {tag}.", [f"Rebase it onto the tag: git rebase --onto {tag} <old base> {name}"])
    tag_commits = log(repo.cwd, f"{repo.merge_base(tag, repo.upstream)}..{tag}")
    return Branch(
        name,
        tag,
        version,
        log(repo.cwd, f"{tag}..{name}"),
        {c.subject for c in tag_commits},
        {p for c in tag_commits for p in c.picked_from()},
    )


@dataclass
class Pick:
    commit: Commit
    source: str  # "upstream" or the branch the commit is taken from

    def line(self) -> str:
        return f"pick {self.commit.sha[:12]} {self.commit.subject}  (from {self.source})"


def main_own(repo: Repo) -> list[Commit]:
    return log(repo.cwd, f"{repo.merge_base(repo.main, repo.upstream)}..{repo.main}")


def plan_main(repo: Repo, data: Data, branches: list[Branch]) -> list[Pick]:
    """Commits made on a release branch that main does not have yet."""
    skipped = data.skipped(repo.main) | data.replaced()
    picks: list[Pick] = []
    seen: set[str] = set()
    for b in branches:
        # Compare without case: upstream sometimes capitalizes a fix it took from us.
        on_main = {
            s.lower()
            for s in out(["log", "--format=%s", f"{repo.merge_base(b.tag, repo.main)}..{repo.main}"], repo.cwd).splitlines()
        }
        for c in b.own:
            if c.picked_from() or c.subject in skipped or c.subject.lower() in on_main or c.subject in seen:
                continue  # an upstream backport, deliberately left out, or already there
            seen.add(c.subject)
            picks.append(Pick(c, b.name))
    return picks


def plan_release(repo: Repo, data: Data, b: Branch, branches: list[Branch], main_commits: list[Commit]) -> list[Pick]:
    """Upstream entries first, in upstream order, then main's commits in order."""
    skipped = data.skipped(b.name)
    picks: list[Pick] = []
    entries = []
    for e in data.upstream:
        if e.subject in skipped or has_pick(b.picked, e.sha) or e.subject in b.subjects:
            continue
        if e.replaces and e.replaces in b.subjects:
            continue  # the branch has our version of the fix
        c = repo.commit(e.sha)
        if not repo.is_ancestor(c.sha, b.name):
            when = int(out(["log", "-1", "--format=%ct", c.sha], repo.cwd))
            entries.append((when, c))
    picks += [Pick(c, "upstream") for _, c in sorted(entries, key=lambda t: t[0])]

    others = [o for o in branches if o.name != b.name]
    # main competes with its VERSION (27.0.0-devel), so a new 27.0 branch picks from main.
    m = re.match(r"(\d+)\.(\d+)\.(\d+)", run(["show", f"{repo.main}:VERSION"], repo.cwd, check=False).stdout)
    main_version = (int(m[1]), int(m[2]), int(m[3])) if m else (1 << 30, 0, 0)
    for c in main_commits:
        if c.subject in b.subjects or c.subject in skipped or repo.main_only(c):
            continue
        # Pick from the closest branch that has it; its code is nearest to the target's.
        source, commit = repo.main, c
        best = distance(b.version, main_version)
        for o in others:
            for oc in o.own:
                if oc.subject == c.subject and distance(b.version, o.version) < best:
                    best, source, commit = distance(b.version, o.version), o.name, oc
        picks.append(Pick(commit, source))
    return picks


def plan(repo: Repo, data: Data, target: str) -> list[Pick]:
    branches = [branch_info(repo, n) for n in data.branches]
    if target == repo.main:
        return plan_main(repo, data, branches)
    b = next(x for x in branches if x.name == target)
    return plan_release(repo, data, b, branches, main_own(repo))


# --- applying ------------------------------------------------------------------


def in_cherry_pick(wt: Path) -> bool:
    return run(["rev-parse", "-q", "--verify", "CHERRY_PICK_HEAD"], wt, check=False).returncode == 0


def unmerged(wt: Path) -> list[str]:
    return out(["diff", "--name-only", "--diff-filter=U"], wt).splitlines()


def worktree_for(repo: Repo, branch: str) -> Path:
    wt = repo.worktrees().get(branch)
    if wt:
        return wt
    path = repo.common / "weaselway-sync" / branch
    if path.exists():
        raise SyncError(
            f"{path} exists but is not a worktree of {branch}.",
            [f"Remove it (rm -rf {shlex.quote(str(path))}; git worktree prune) and run the command again."],
        )
    print(f"Checking out {branch} in {path} ...")
    run(["worktree", "prune"], repo.cwd)
    run(["worktree", "add", "-q", str(path), branch], repo.cwd)
    return path


def check_clean(target: str, wt: Path) -> None:
    if in_cherry_pick(wt):
        raise Stopped(
            f"A cherry-pick is still in progress on {target} in {wt}.",
            [f"Resolve it, `git -C {wt} add` the files and run: {CMD} continue",
             f"Or drop it: git -C {wt} cherry-pick --abort"],
        )
    if out(["status", "--porcelain", "--untracked-files=no"], wt):
        raise SyncError(
            f"The worktree of {target} ({wt}) has uncommitted changes.",
            ["Commit or stash them, then run the command again."],
        )


def apply(repo: Repo, target: str, picks: list[Pick]) -> None:
    wt = worktree_for(repo, target)
    check_clean(target, wt)
    for p in picks:
        print(f"[{target}] {p.line()}")
        args = ["cherry-pick", *(["-x"] if p.source == "upstream" else []), p.commit.sha]
        r = run(args, wt, check=False)
        if r.returncode == 0:
            continue
        sha = p.commit.sha[:12]
        if not in_cherry_pick(wt):
            raise SyncError(
                f"Cherry-picking {sha} onto {target} failed:\n{(r.stderr or r.stdout).strip()}",
                [f"Check the worktree {wt}, then run: {CMD} sync"],
            )
        files = unmerged(wt)
        if not files and run(["diff", "--cached", "--quiet"], wt, check=False).returncode == 0:
            run(["cherry-pick", "--skip"], wt)
            raise Stopped(
                f'Cherry-picking {sha} "{p.commit.subject}" onto {target} changed nothing: '
                f"{target} already has this change under another subject.",
                ["Record why, then run sync again:",
                 f"  If an upstream commit replaced our commit: {CMD} replace '<our subject>' <upstream sha>",
                 f"  Otherwise: {CMD} skip {target} {sha} --why '<reason>'",
                 f"  {CMD} sync"],
            )
        raise Stopped(
            f'Cherry-picking {sha} "{p.commit.subject}" (from {p.source}) onto {target} '
            "stopped with conflicts in:\n" + "\n".join(f"  {f}" for f in files),
            [f"The conflict is in the worktree {wt}. To go on:",
             "  1. Resolve the conflicts there. rerere may have resolved some files already;",
             "     they have no conflict markers left but still need `git add`.",
             f"  2. Stage the result: git -C {wt} add <files>",
             f"  3. Run: {CMD} continue",
             "If the commit does not belong on this branch:",
             f"  git -C {wt} cherry-pick --abort",
             f"  {CMD} skip {target} {sha} --why '<reason>'",
             f"  {CMD} sync"],
        )


# --- commands ------------------------------------------------------------------


def targets_of(repo: Repo, data: Data, names: list[str]) -> list[str]:
    if not data.branches:
        raise SyncError("No release branches are tracked.", [f"Track one: {CMD} track mesa-X.Y.Z-wsl"])
    allowed = [repo.main, *data.branches]
    for n in names:
        if n not in allowed:
            raise SyncError(f"{n} is neither {repo.main} nor a tracked release branch.", [f"Tracked: {', '.join(data.branches)}"])
    # main first: commits made on a release branch reach main before the others.
    return [t for t in allowed if not names or t in names]


def cmd_status(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    for t in targets_of(repo, data, args.branches):
        picks = plan(repo, data, t)
        print(f"{t}: {'up to date' if not picks else f'{len(picks)} to pick'}")
        for p in picks:
            print(f"  {p.line()}")
    branches = [branch_info(repo, n) for n in data.branches]
    for e in data.upstream:
        if branches and all(b.in_tag(e) for b in branches):
            print(f"Every tracked tag contains {e.sha[:12]} {e.subject}; remove it with: {CMD} remove {e.sha[:12]}")


def cmd_sync(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    repo.require_signing()
    for t in targets_of(repo, data, args.branches):
        picks = plan(repo, data, t)
        if not picks:
            print(f"{t}: up to date")
            continue
        apply(repo, t, picks)
        print(f"{t}: picked {len(picks)}")
    print("Done. Nothing was pushed.")


def cmd_continue(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    repo.require_signing()
    wts = repo.worktrees()
    for t in targets_of(repo, data, []):
        wt = wts.get(t)
        if not wt or not in_cherry_pick(wt):
            continue
        files = unmerged(wt)
        if files:
            raise Stopped(
                f"{t} still has unresolved files in {wt}:\n" + "\n".join(f"  {f}" for f in files),
                [f"Resolve them, `git -C {wt} add` them and run {CMD} continue again."],
            )
        if run(["diff", "--cached", "--quiet"], wt, check=False).returncode == 0:
            sha = out(["rev-parse", "--short=12", "CHERRY_PICK_HEAD"], wt)
            raise Stopped(
                f"The resolved cherry-pick of {sha} on {t} changes nothing.",
                [f"Drop it: git -C {wt} cherry-pick --skip",
                 f"Record why: {CMD} skip {t} {sha} --why '<reason>'",
                 f"  or, if upstream replaced our commit: {CMD} replace '<our subject>' <upstream sha>",
                 f"Then run: {CMD} sync"],
            )
        run(["-c", "core.editor=true", "cherry-pick", "--continue"], wt)
        print(f"[{t}] committed {out(['log', '-1', '--format=%h %s'], wt)}")
    cmd_sync(repo, data, args)


def subject_of(repo: Repo, ref: str) -> str:
    """The subject of a commit, or ref itself if it is not a commit."""
    sha = repo.verify(ref) if " " not in ref else None
    return repo.commit(sha).subject if sha else ref


def known_subject(repo: Repo, data: Data, subject: str) -> bool:
    if subject in {c.subject for c in main_own(repo)}:
        return True
    return any(subject in {c.subject for c in branch_info(repo, n).own} for n in data.branches)


def cmd_backport(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    c = repo.commit(args.sha)
    if any(e.sha == c.sha for e in data.upstream):
        raise SyncError(f"{c.sha[:12]} is already listed.", [f"Remove it first to change it: {CMD} remove {c.sha[:12]}"])
    if not repo.is_ancestor(c.sha, repo.upstream):
        print(f"Warning: {c.sha[:12]} is not on {repo.upstream}.")
    data.upstream.append(Entry(c.sha, c.subject, args.why))
    save_data(repo, data, f"wsl-backports: backport {c.sha[:12]} ({c.subject})")


def cmd_replace(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    c = repo.commit(args.sha)
    ours = subject_of(repo, args.ours)
    if not known_subject(repo, data, ours):
        print(f'Warning: no commit "{ours}" on {repo.main} or a tracked release branch.')
    entry = next((e for e in data.upstream if e.sha == c.sha), None)
    if entry is None:
        entry = Entry(c.sha, c.subject, args.why)
        data.upstream.append(entry)
    entry.replaces = ours
    if args.why:
        entry.why = args.why
    save_data(repo, data, f"wsl-backports: {c.sha[:12]} replaces \"{ours}\"")


def cmd_skip(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    if args.branch not in (repo.main, *data.branches):
        raise SyncError(f"{args.branch} is neither {repo.main} nor a tracked release branch.")
    subject = subject_of(repo, args.commit)
    if subject in data.skipped(args.branch):
        raise SyncError(f'"{subject}" is already skipped on {args.branch}.')
    data.skip.append(Skip(args.branch, subject, args.why))
    save_data(repo, data, f"wsl-backports: skip \"{subject}\" on {args.branch}")


def cmd_remove(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    what = args.what
    before = len(data.upstream) + len(data.skip)
    data.upstream = [e for e in data.upstream if not (len(what) >= 7 and e.sha.startswith(what)) and e.subject != what]
    data.skip = [s for s in data.skip if s.subject != what]
    if len(data.upstream) + len(data.skip) == before:
        raise SyncError(f"Nothing in {DATA_FILE} matches {what!r}.", ["Give an upstream sha (7+ characters) or an exact subject."])
    save_data(repo, data, f"wsl-backports: remove {what}")


def cmd_track(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    if args.branch in data.branches:
        raise SyncError(f"{args.branch} is already tracked.")
    branch_info(repo, args.branch)  # validates name, branch and tag
    data.branches.append(args.branch)
    save_data(repo, data, f"wsl-backports: track {args.branch}")


def cmd_untrack(repo: Repo, data: Data, args: argparse.Namespace) -> None:
    if args.branch not in data.branches:
        raise SyncError(f"{args.branch} is not tracked.", [f"Tracked: {', '.join(data.branches) or 'none'}"])
    data.branches.remove(args.branch)
    data.skip = [s for s in data.skip if s.branch != args.branch]
    save_data(repo, data, f"wsl-backports: untrack {args.branch}")


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="weaselway-sync.py", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    p.add_argument("-C", "--repo", type=Path, default=Path.cwd(), help="the mesa repository (default: .)")
    p.add_argument("--main", default="main", help="the leading branch (default: main)")
    p.add_argument("--upstream-ref", default="upstream/main", help="upstream's main branch (default: upstream/main)")
    p.add_argument("--allow-unsigned", action="store_true", help="allow unsigned commits (for tests)")
    sub = p.add_subparsers(dest="command", required=True, metavar="COMMAND")

    def targets(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("branches", nargs="*", metavar="BRANCH", help="main or tracked release branches (default: all)")

    sp = sub.add_parser("status", help="show what sync would pick")
    targets(sp)
    sp.set_defaults(func=cmd_status)
    sp = sub.add_parser("sync", help="pick missing commits: release branches -> main -> release branches")
    targets(sp)
    sp.set_defaults(func=cmd_sync)
    sp = sub.add_parser("continue", help="commit a resolved cherry-pick and sync on")
    targets(sp)
    sp.set_defaults(func=cmd_continue)

    sp = sub.add_parser("backport", help="give the release branches an upstream commit")
    sp.add_argument("sha", help="the upstream commit")
    sp.add_argument("--why", default="", help="why the branches need it")
    sp.set_defaults(func=cmd_backport)
    sp = sub.add_parser("replace", help="record that an upstream commit replaced one of ours on main")
    sp.add_argument("ours", help="our commit, as a commit or its subject")
    sp.add_argument("sha", help="the upstream commit")
    sp.add_argument("--why", default="")
    sp.set_defaults(func=cmd_replace)
    sp = sub.add_parser("skip", help="keep a commit off a branch")
    sp.add_argument("branch", help="main or a tracked release branch")
    sp.add_argument("commit", help="the commit, or its subject")
    sp.add_argument("--why", required=True, help="why the branch must not get it")
    sp.set_defaults(func=cmd_skip)
    sp = sub.add_parser("remove", help="remove upstream or skip entries")
    sp.add_argument("what", help="an upstream sha, or an exact subject")
    sp.set_defaults(func=cmd_remove)
    sp = sub.add_parser("track", help="sync a release branch")
    sp.add_argument("branch", help="mesa-X.Y.Z-wsl")
    sp.set_defaults(func=cmd_track)
    sp = sub.add_parser("untrack", help="stop syncing a release branch")
    sp.add_argument("branch")
    sp.set_defaults(func=cmd_untrack)
    return p


def main(argv: list[str] | None = None) -> int:
    global CMD
    args = parser().parse_args(argv)
    script = Path(sys.argv[0])
    call = ["python3", str(script.resolve()) if script.is_file() else "weaselway-sync.py"]
    if args.repo != Path.cwd():
        call += ["-C", str(args.repo)]
    if args.main != "main":
        call += ["--main", args.main]
    if args.upstream_ref != "upstream/main":
        call += ["--upstream-ref", args.upstream_ref]
    if args.allow_unsigned:
        call.append("--allow-unsigned")
    CMD = shlex.join(call)
    try:
        repo = Repo(args.repo, args.main, args.upstream_ref, args.allow_unsigned)
        args.func(repo, load_data(repo), args)
    except SyncError as e:
        print(f"\nerror: {e}", file=sys.stderr)
        for h in e.hints:
            print(h, file=sys.stderr)
        return 2 if isinstance(e, Stopped) else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
