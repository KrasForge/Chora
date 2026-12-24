"""Runs one operation in a process of its own, so that a runaway or crashing job cannot take the server along,
and a canceled one stops at once."""

import json
import os
import signal
import sys
from pathlib import Path
from typing import Any

import anyio

from chora.canonical import dumps
from chora.errors import ChoraError

TIMEOUT_S = 300
MEMORY = 6 << 30  # of addresses; the real limit is the container's, and there the job is stopped before the server


async def run(root: Path, operation: str, arguments: dict[str, Any], timeout: float = TIMEOUT_S) -> str:
    request = json.dumps({"root": str(root), "operation": operation, "arguments": arguments, "seconds": timeout}).encode()
    argv = [sys.executable, "-P", "-m", "chora.jobs"]
    process = await anyio.open_process(argv, stderr=None, start_new_session=True)
    out = bytearray()
    try:
        with anyio.move_on_after(timeout) as limit:
            try:
                await process.stdin.send(request)
                await process.stdin.aclose()
            except (anyio.BrokenResourceError, anyio.ClosedResourceError):
                pass  # it ended early; its status says why
            async for chunk in process.stdout:
                out += chunk
            await process.wait()
    finally:  # also when the caller cancels
        if process.returncode is None:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        with anyio.CancelScope(shield=True):
            await process.wait()
            await process.aclose()
    if limit.cancelled_caught:
        raise ChoraError("limit.time", f"the job was stopped after {timeout:g} s")
    try:
        answer = json.loads(bytes(out))
        if process.returncode or not isinstance(answer, dict):
            raise ValueError
    except ValueError:
        raise ChoraError("job.crashed", f"the job ended with status {process.returncode}; it may have run out of memory") from None
    if "error" in answer:
        raise ChoraError(*answer["error"])
    return answer["result"]


def _confine(seconds: float) -> None:
    try:
        import resource

        resource.setrlimit(resource.RLIMIT_AS, (MEMORY, MEMORY))
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        cpu = int(seconds * (os.cpu_count() or 1)) + 1  # ends it even if the server died
        resource.setrlimit(resource.RLIMIT_CPU, (cpu, cpu))
        Path("/proc/self/oom_score_adj").write_text("1000")
    except (ImportError, ValueError, OSError):
        pass  # not available everywhere; the time limit still holds


def main() -> int:
    request = json.loads(sys.stdin.buffer.read())
    _confine(request["seconds"])
    from chora.service import OPERATIONS
    from chora.workspace import Workspace

    try:
        result = OPERATIONS[request["operation"]](Workspace(Path(request["root"])), **request["arguments"])
        print(dumps({"result": result}))
    except ChoraError as exc:
        print(json.dumps({"error": [exc.code, exc.detail]}))
    except MemoryError:
        print(json.dumps({"error": ["limit.memory", "the job needs too much memory"]}))
    except Exception as exc:  # noqa: BLE001 the traceback goes to the log, the caller gets the kind of fault
        import traceback

        traceback.print_exc()
        print(json.dumps({"error": ["internal", f"unexpected {type(exc).__name__}"]}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
