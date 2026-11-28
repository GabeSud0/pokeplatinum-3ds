"""Regression tests: nested build/ checkouts must stay worktree-safe."""
from __future__ import annotations

import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from git_checkout import (
    is_git_checkout,
    is_linked_worktree,
    remove_checkout,
    worktree_destroy_message,
)


class GitCheckoutHelpersTests(unittest.TestCase):
    def test_detects_ordinary_clone_and_linked_worktree(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            clone = root / "clone"
            clone.mkdir()
            (clone / ".git").mkdir()
            worktree = root / "worktree"
            worktree.mkdir()
            (worktree / ".git").write_text(
                "gitdir: /fake/repo/.git/worktrees/worktree\n", encoding="utf-8"
            )
            plain = root / "plain"
            plain.mkdir()

            self.assertTrue(is_git_checkout(clone))
            self.assertFalse(is_linked_worktree(clone))
            self.assertTrue(is_git_checkout(worktree))
            self.assertTrue(is_linked_worktree(worktree))
            self.assertFalse(is_git_checkout(plain))
            self.assertFalse(is_linked_worktree(plain))

    def test_remove_checkout_deletes_ordinary_clone(self):
        with tempfile.TemporaryDirectory() as tmp:
            clone = Path(tmp) / "clone"
            clone.mkdir()
            (clone / ".git").mkdir()
            (clone / "file.txt").write_text("x", encoding="utf-8")
            remove_checkout(clone)
            self.assertFalse(clone.exists())

    def test_remove_checkout_refuses_linked_worktree(self):
        with tempfile.TemporaryDirectory() as tmp:
            worktree = Path(tmp) / "NitroSDK"
            worktree.mkdir()
            (worktree / ".git").write_text(
                "gitdir: /fake/repo/.git/worktrees/NitroSDK\n", encoding="utf-8"
            )
            (worktree / "keep.txt").write_text("stay", encoding="utf-8")
            with self.assertRaises(SystemExit) as ctx:
                remove_checkout(worktree)
            self.assertIn("linked git worktree", str(ctx.exception))
            self.assertIn("Could not recreate the worktree", str(ctx.exception))
            self.assertTrue(worktree.exists())
            self.assertEqual((worktree / "keep.txt").read_text(encoding="utf-8"), "stay")

    def test_bootstrap_clean_keeps_linked_worktree(self):
        import bootstrap

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            upstream = root / "upstream"
            sdk = root / "NitroSDK"
            nns = root / "NitroSystem"
            for path in (upstream, sdk, nns):
                path.mkdir()
                (path / ".git").write_text(
                    f"gitdir: /fake/repo/.git/worktrees/{path.name}\n", encoding="utf-8"
                )
                (path / "marker").write_text("ok", encoding="utf-8")
            ordinary = root / "ordinary-clone"
            ordinary.mkdir()
            (ordinary / ".git").mkdir()
            (ordinary / "gone.txt").write_text("x", encoding="utf-8")

            with (
                patch.object(bootstrap, "UPSTREAM_DIR", upstream),
                patch.object(bootstrap, "BUILD_DIR", root),
                patch.object(bootstrap, "SUBPROJECTS", ("NitroSDK", "NitroSystem")),
            ):
                # Also exercise remove_checkout on a non-subproject clone via helper.
                remove_checkout(ordinary)
                bootstrap.clean_fetched_sources()

            self.assertFalse(ordinary.exists())
            for path in (upstream, sdk, nns):
                self.assertTrue(path.exists(), path)
                self.assertTrue((path / "marker").is_file())
                self.assertTrue(is_linked_worktree(path))

    def test_worktree_message_names_path(self):
        msg = worktree_destroy_message(Path("build/upstream"))
        self.assertIn("build/upstream", msg)
        self.assertIn("linked git worktree", msg)


if __name__ == "__main__":
    unittest.main()
