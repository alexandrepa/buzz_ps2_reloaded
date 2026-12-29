"""Thin, testable wrappers around external command-line tools.

The Core never calls :mod:`subprocess` directly; it goes through these helpers
so external tools can be located, version-checked, and (in tests) mocked behind
one seam. See the spec's "Mocking External Tools" requirement.
"""
from __future__ import annotations

import os
import shutil
import subprocess
from dataclasses import dataclass

from ..core.exceptions import ExternalToolError


def find_tool(name: str, env_var: str | None = None) -> str | None:
    """Return an absolute path to ``name`` (honouring ``env_var`` override)."""
    if env_var and os.environ.get(env_var):
        cand = os.environ[env_var]
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return shutil.which(name)


def require_tool(name: str, env_var: str | None = None) -> str:
    path = find_tool(name, env_var)
    if not path:
        hint = f" (set ${env_var})" if env_var else ""
        raise ExternalToolError(name, f"not found on PATH{hint}")
    return path


@dataclass
class RunResult:
    returncode: int
    stdout: str
    stderr: str


def run(argv: list[str], *, check: bool = True, capture: bool = True,
        cwd: str | None = None, timeout: float | None = None) -> RunResult:
    """Run a command, raising :class:`ExternalToolError` on failure."""
    try:
        proc = subprocess.run(
            argv, capture_output=capture, text=True, cwd=cwd, timeout=timeout)
    except FileNotFoundError as exc:
        raise ExternalToolError(argv[0], "executable not found") from exc
    except subprocess.TimeoutExpired as exc:
        raise ExternalToolError(argv[0], f"timed out after {timeout}s") from exc
    res = RunResult(proc.returncode, proc.stdout or "", proc.stderr or "")
    if check and proc.returncode != 0:
        tail = (res.stderr or res.stdout)[-400:]
        raise ExternalToolError(argv[0], tail, returncode=proc.returncode)
    return res


def has_ffmpeg() -> bool:
    return find_tool("ffmpeg", "FFMPEG") is not None
