"""Solids of a STEP assembly with their names. The CAD kernel is large, native and reads untrusted files, so
it runs in its own process with a limit on memory and time."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

from chora.errors import ChoraError

KERNEL = "cadquery-ocp 8.0.1.1.0"
TOLERANCE_MM = 0.05
ANGLE_RAD = 0.3
TIMEOUT_S = 120


def solids(data: bytes) -> list[tuple[str, np.ndarray, np.ndarray]]:
    """Name in the assembly (``U1`` or ``U1/lead``), corners in metres, and triangles of each solid."""
    if not data.lstrip().startswith(b"ISO-10303-21"):
        raise ChoraError("step.invalid", "this is not a STEP file")
    python = os.environ.get("CHORA_STEP_PYTHON", sys.executable)
    with tempfile.TemporaryDirectory(prefix="chora-step-") as tmp:
        source, target = Path(tmp, "in.step"), Path(tmp, "out.npz")
        source.write_bytes(data)
        argv = [python, "-I", str(Path(__file__).with_name("_step_worker.py")), str(source), str(target), str(TOLERANCE_MM), str(ANGLE_RAD), KERNEL.split()[1]]
        try:
            done = subprocess.run(argv, capture_output=True, timeout=TIMEOUT_S, cwd=tmp, env={"PATH": "/usr/bin:/bin"}, check=False)
        except subprocess.TimeoutExpired:
            raise ChoraError("step.timeout", f"reading the solids took longer than {TIMEOUT_S} s") from None
        except OSError as exc:
            raise ChoraError("step.unavailable", f"cannot start {python}: {exc.strerror}") from None
        if done.returncode == 3:
            raise ChoraError("step.unavailable", f"{KERNEL} is not installed for {python}; set CHORA_STEP_PYTHON to a Python that has it")
        if done.returncode or not target.is_file():
            raise ChoraError("step.invalid", "the CAD kernel could not read a solid from the file")
        with np.load(target, allow_pickle=False) as found:
            return [(str(name), found[f"v{i}"], found[f"t{i}"]) for i, name in enumerate(found["names"])]
