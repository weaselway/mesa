#!/usr/bin/env python3
"""End-to-end test of weaselway-sync.py on a scratch repository.

    python3 weaselway-sync-test.py
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "weaselway-sync.py"
ENV = {
    **os.environ,
    "GIT_CONFIG_GLOBAL": os.devnull,
    "GIT_CONFIG_NOSYSTEM": "1",
    "GIT_AUTHOR_NAME": "t",
    "GIT_AUTHOR_EMAIL": "t@example.com",
    "GIT_COMMITTER_NAME": "t",
    "GIT_COMMITTER_EMAIL": "t@example.com",
}


class SyncTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self.tmp.name) / "mesa"
        self.repo.mkdir()
        self.git("init", "-q", "-b", "up")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def git(self, *args: str, cwd: Path | None = None) -> str:
        return subprocess.run(
            ["git", *args], cwd=cwd or self.repo, env=ENV, check=True, text=True, capture_output=True
        ).stdout.strip()

    def commit(self, subject: str, **files: str) -> str:
        for name, text in files.items():
            path = self.repo / ".".join(name.rsplit("_", 1))  # conflict_txt -> conflict.txt, VERSION -> VERSION
            path.write_text(text)
            self.git("add", str(path))
        self.git("commit", "-q", "-m", subject)
        return self.git("rev-parse", "HEAD")

    def sync(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "-C", str(self.repo), "--upstream-ref", "up", "--allow-unsigned", *args],
            env=ENV, text=True, capture_output=True,
        )

    def ok(self, *args: str) -> str:
        r = self.sync(*args)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def subjects(self, rng: str) -> list[str]:
        return self.git("log", "--format=%s", rng).splitlines()

    def test_sync(self) -> None:
        self.commit("base", conflict_txt="x\n", VERSION="1.1.0-devel\n")
        # Two upstream point releases on a stable branch.
        self.git("switch", "-q", "-c", "stable")
        self.commit("stable: one", s_txt="1\n")
        self.git("tag", "mesa-1.0.0")
        self.commit("stable: two", s_txt="2\n")
        self.git("tag", "mesa-1.0.1")
        # Upstream main moves on; U3 is upstream's version of our "fix thing".
        self.git("switch", "-q", "up")
        u1 = self.commit("upstream: fix things", fix_txt="fix\n")
        u3 = self.commit("upstream: Fix thing properly", better_txt="b\n")
        # main: our stack on upstream main.
        self.git("switch", "-q", "-c", "main")
        self.commit("ours: one", our_txt="o1\n")
        self.commit("docs: note", WEASELWAY_md="docs\n")
        self.commit("ours: two", our2_txt="o2\n")
        self.commit("ours: three", conflict_txt="main\n")
        # The release branches, with commits made on them first.
        self.git("switch", "-q", "-c", "mesa-1.0.0-wsl", "mesa-1.0.0")
        self.commit("ours: one", our_txt="o1\n")
        self.commit("ours: made on release", rel_txt="r\n")
        self.commit("ours: fix thing", old_txt="old\n")
        self.commit("ours: release tweak", conflict_txt="release\n")
        self.git("switch", "-q", "-c", "mesa-1.0.1-wsl", "mesa-1.0.1")
        self.commit("ours: one", our_txt="o1\n")
        self.commit("ours: made on 1.0.1", r101_txt="r\n")
        self.git("switch", "-q", "up")  # main is not checked out: data commits go through plumbing

        self.ok("track", "mesa-1.0.0-wsl")
        self.ok("track", "mesa-1.0.1-wsl")
        self.ok("backport", u1[:12], "--why", "needed")
        self.ok("replace", "ours: fix thing", u3)
        self.assertIn("1.0.0", self.git("show", "main:wsl-backports.json"))

        status = self.ok("status")
        self.assertIn("ours: made on release", status)
        self.assertNotIn("docs: note", status)

        # Every conflict is in conflict.txt; an agent would resolve it like this.
        outputs = []
        r = self.sync("sync")
        conflicts = 0
        while r.returncode == 2:
            outputs.append(r.stdout + r.stderr)
            self.assertIn("conflict.txt", r.stderr)
            self.assertIn("continue", r.stderr)
            paths = [Path(line[len("worktree "):]) for line in self.git("worktree", "list", "--porcelain").splitlines()
                     if line.startswith("worktree ")]
            wt = next(p for p in paths if (Path(self.git("rev-parse", "--absolute-git-dir", cwd=p)) / "CHERRY_PICK_HEAD").exists())
            (wt / "conflict.txt").write_text(f"merged {conflicts}\n")
            self.git("add", "conflict.txt", cwd=wt)
            conflicts += 1
            self.assertLess(conflicts, 10, "sync does not converge")
            r = self.sync("continue")
        outputs.append(r.stdout + r.stderr)
        self.assertEqual(r.returncode, 0, "\n".join(outputs))
        self.assertGreater(conflicts, 0)
        log = "\n".join(outputs)

        main = self.subjects("up..main")
        for s in ("ours: made on release", "ours: release tweak", "ours: made on 1.0.1"):
            self.assertIn(s, main)
        self.assertNotIn("ours: fix thing", main)  # upstream replaced it

        for b in ("mesa-1.0.0-wsl", "mesa-1.0.1-wsl"):
            tag = b.removesuffix("-wsl")
            got = self.subjects(f"{tag}..{b}")
            for s in ("upstream: fix things", "ours: two", "ours: three", "ours: made on release", "ours: made on 1.0.1"):
                self.assertIn(s, got, b)
            self.assertNotIn("docs: note", got)
            self.assertEqual(got.count("ours: one"), 1)
            msg = self.git("log", "-1", "--format=%B", "--grep=^upstream: fix things", b)
            self.assertIn(f"(cherry picked from commit {u1})", msg)
        # 1.0.0 has our version of the fix, 1.0.1 gets upstream's.
        self.assertNotIn("upstream: Fix thing properly", self.subjects("mesa-1.0.0..mesa-1.0.0-wsl"))
        self.assertIn("upstream: Fix thing properly", self.subjects("mesa-1.0.1..mesa-1.0.1-wsl"))
        # The 1.0.1 commit reaches 1.0.0 from the closest release branch, not from main.
        self.assertIn("ours: made on 1.0.1  (from mesa-1.0.1-wsl)", log)

        status = self.ok("status")
        self.assertEqual(status.count("up to date"), 3, status)
        self.assertIn("up to date", self.ok("sync", "mesa-1.0.0-wsl"))

        # Data commands now commit in main's worktree.
        self.ok("skip", "mesa-1.0.0-wsl", "ours: two", "--why", "test")
        self.ok("remove", "ours: two")
        bad = self.sync("skip", "mesa-9.9.9-wsl", "x", "--why", "y")
        self.assertEqual(bad.returncode, 1)
        self.assertIn("neither main nor a tracked release branch", bad.stderr)


if __name__ == "__main__":
    unittest.main()
