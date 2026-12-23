"""10,000 runs of the lending cascade on 3 threads. CHORA-205 asks for under 5 seconds with a verified receipt."""

import json
import tempfile
import time
from pathlib import Path

from load_graph import cpu

from chora import keys, sweep
from chora.canonical import dumps, loads

ROOT = Path(__file__).parents[1] / "examples"


def main() -> None:
    model, spec = (loads((ROOT / kind / "lending_cascade.json").read_text()) for kind in ("models", "sweeps"))
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        (tmp / "trusted.json").write_text(dumps({"schema": "chora.trusted-keys-v1", "keys": [keys.new_key(tmp / "key")]}))
        times = []
        for _ in range(3):
            start = time.perf_counter()
            run = sweep.run_sweep(model, spec, keys.load_key(tmp / "key"), workers=3)
            run.save(tmp / "run")
            times.append(time.perf_counter() - start)
        sweep.verify_run(tmp / "run", keys.load_trusted(tmp / "trusted.json"), replay=True)
    seconds = sorted(times)[1]
    print(json.dumps({"runs": run.receipt["runs"], "ticks_each": model["ticks"], "breaches": run.receipt["breaches"], "threads": 3, "median_s": round(seconds, 2), "cpu": cpu(), "receipt": "verified and replayed",
                      "limit_s": 5, "passed": seconds < 5}))


if __name__ == "__main__":
    main()
