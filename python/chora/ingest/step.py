"""STEP solids. The CAD kernel runs in its own process with limits, because it is large, native and
reads untrusted files. The length unit is checked first by the engine's own scanner."""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

import numpy as np

from chora import _engine
from chora.canonical import sha256
from chora.errors import ChoraError
from chora.native import call

TOLERANCE_M = 0.0001  # chord error, 0.1 mm: one scene unit
ANGLE_RAD = 0.2
KERNEL = "cadquery-ocp 8.0.1.1.0"
TIMEOUT_S = 120


def tessellate(data: bytes) -> tuple[np.ndarray, np.ndarray, dict[str, Any]]:
    """Vertices in metres, triangle indices, and how they were made."""
    info = json.loads(call(_engine.step_info, data.decode("latin-1")))
    python = os.environ.get("CHORA_STEP_PYTHON", sys.executable)
    with tempfile.TemporaryDirectory(prefix="chora-step-") as tmp:
        source, target = Path(tmp, "in.step"), Path(tmp, "out.npz")
        source.write_bytes(data)
        worker = Path(__file__).with_name("_step_worker.py")
        argv = [python, "-I", str(worker), str(source), str(target), str(TOLERANCE_M), str(ANGLE_RAD), KERNEL.split()[1]]
        try:
            done = subprocess.run(argv, capture_output=True, timeout=TIMEOUT_S, cwd=tmp, env={"PATH": "/usr/bin:/bin"}, check=False)
        except subprocess.TimeoutExpired:
            raise ChoraError("step.timeout", f"tessellation took longer than {TIMEOUT_S} s") from None
        except OSError as exc:
            raise ChoraError("step.unavailable", f"cannot start {python}: {exc.strerror}") from None
        if done.returncode == 3:
            raise ChoraError("step.unavailable", f"{KERNEL} is not installed for {python}")
        if done.returncode or not target.is_file():
            raise ChoraError("step.invalid", "the CAD kernel could not read a solid from the file")
        with np.load(target, allow_pickle=False) as mesh:
            vertices, triangles = mesh["v"], mesh["t"]
    how = {"kernel": KERNEL, "tolerance": 1, "angle_mrad": round(ANGLE_RAD * 1000), "unit": info["unit"], "source_sha256": sha256(data)}
    return vertices, triangles, how
