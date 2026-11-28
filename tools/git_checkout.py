"""Helpers for nested git checkouts under build/ (including T3-linked worktrees).

T3 Code can link folders such as build/upstream, build/NitroSDK,
build/NitroSystem, build/metang, and build/pycgfx as git worktrees of the
project's copies. In those checkouts, .git is a *file* pointing at the main
repo's worktrees admin directory. Scripts must never shutil.rmtree those
paths or replace them with an independent clone.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path


def is_git_checkout(path: Path) -> bool:
    """True if path has a .git file (linked worktree) or directory (clone)."""
    return (path / ".git").exists()


def is_linked_worktree(path: Path) -> bool:
    """True when path is a linked worktree (.git is a file, not a directory)."""
    return (path / ".git").is_file()


def worktree_destroy_message(path: Path) -> str:
    rel = path.as_posix()
    return (
        f"{rel} is a linked git worktree (its .git is a file). "
        "Do not delete it or replace it with a fresh clone — that breaks "
        "T3 Code TaskFolders restore with "
        "'Could not recreate the worktree'.\n"
        "Reset in place instead (bootstrap.py --clean does this), or recreate "
        "the worktree from the project root outside the agent checkout."
    )


def remove_checkout(path: Path) -> None:
    """Delete an ordinary clone. Refuse to destroy a linked worktree."""
    if not path.exists():
        return
    if is_linked_worktree(path):
        sys.exit(worktree_destroy_message(path))
    shutil.rmtree(path)


def _git(args: list[str], *, cwd: Path, capture: bool = False) -> str:
    result = subprocess.run(
        ["git", *args],
        cwd=cwd,
        check=False,
        text=True,
        capture_output=capture,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip() if capture else ""
        sys.exit(f"git {' '.join(args)} failed{': ' + detail if detail else ''}")
    return (result.stdout or "").strip() if capture else ""


def sync_checkout(path: Path, url: str, commit: str) -> None:
    """Fetch and detach at commit inside an existing clone or linked worktree."""
    remotes = _git(["remote"], cwd=path, capture=True).split()
    if "origin" in remotes:
        _git(["remote", "set-url", "origin", url], cwd=path)
    else:
        _git(["remote", "add", "origin", url], cwd=path)
    _git(["fetch", "--quiet", "--depth", "1", "origin", commit], cwd=path)
    _git(["checkout", "--quiet", "--force", "--detach", "FETCH_HEAD"], cwd=path)
    _git(["clean", "-fdx", "--quiet"], cwd=path)
