"""Runs one operation in a child process, so that a runaway or crashing job cannot take the server along."""

import json
import subprocess
import sys
from pathlib import Path
from typing import Any

from chora.canonical import dumps
from chora.errors import ChoraError

TIMEOUT_S = 120
MEMORY = 4 << 30


def run(root: Path, operation: str, arguments: dict[str, Any], timeout: float = TIMEOUT_S) -> str:
    request = json.dumps({"root": str(root), "operation": operation, "arguments": arguments})
    argv = [sys.executable, "-P", "-m", "chora.jobs"]
    try:
        done = subprocess.run(argv, input=request.encode(), capture_output=True, timeout=timeout, check=False)
    except subprocess.TimeoutExpired:
        raise ChoraError("limit.time", f"the job was stopped after {timeout:g} s") from None
    try:
        answer = json.loads(done.stdout)
        if done.returncode or not isinstance(answer, dict):
            raise ValueError
    except ValueError:
        raise ChoraError("job.crashed", f"the job ended with status {done.returncode}") from None
    if "error" in answer:
        raise ChoraError(*answer["error"])
    return answer["result"]


def main() -> int:
    try:
        import resource

        resource.setrlimit(resource.RLIMIT_AS, (MEMORY, MEMORY))
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    except (ImportError, ValueError, OSError):
        pass  # not available everywhere; the time limit still holds
    from chora.gate import judge
    from chora.service import OPERATIONS
    from chora.workspace import Workspace

    request = json.loads(sys.stdin.buffer.read())
    try:
        result = (OPERATIONS | {"judge": judge})[request["operation"]](Workspace(Path(request["root"])), **request["arguments"])
        print(dumps({"result": result}))
    except ChoraError as exc:
        print(json.dumps({"error": [exc.code, exc.detail]}))
    except MemoryError:
        print(json.dumps({"error": ["limit.memory", "the job needs too much memory"]}))
    except Exception as exc:  # the traceback goes to the log, the caller gets the kind of fault
        import traceback

        traceback.print_exc()
        print(json.dumps({"error": ["internal", f"unexpected {type(exc).__name__}"]}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
