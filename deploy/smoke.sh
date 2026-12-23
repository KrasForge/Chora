#!/usr/bin/env bash
# smoke.sh IMAGE: without a network, the image imports the lobby, refuses the blocked exit, approves the
# moved crate, gets the same state hashes and pictures as on every other machine, and verifies its receipts by replay.
set -euo pipefail
image=$1
root=$(cd "$(dirname "$0")/.." && pwd)
docker run --rm -i --network=none --read-only --cap-drop=ALL --security-opt=no-new-privileges \
  --tmpfs /tmp:size=1g --tmpfs /work:size=1g,uid=10001,gid=10001 \
  -v "$root/examples/lobby:/example:ro" --entrypoint python "$image" - <<'PY'
import json, shutil, subprocess, sys
from pathlib import Path

def chora(*args, code=0):
    done = subprocess.run(["chora", *args], capture_output=True, text=True)
    if done.returncode != code:
        sys.exit(f"chora {args[0]}: exit {done.returncode}, expected {code}\n{done.stdout}{done.stderr}")
    return done.stdout

shutil.copytree("/example", "lobby")
Path("trusted.json").write_text(chora("keygen", "key.pem"))
expected = dict(reversed(line.split()) for line in Path("lobby/expected.sha256").read_text().splitlines())
simulations = json.loads(Path("lobby/expected-simulation.json").read_text())
for name, approved in (("blocked", False), ("moved", True)):
    code = 0 if approved else 3
    scene = json.loads(chora("import-scene", f"lobby/{name}.json"))["scene"]
    answer = json.loads(chora("simulate", scene, "lobby/scenario.json", "--key", "key.pem", code=code))
    assert answer["ok"] and answer["approved"] is approved, answer
    drawn = {f"{name}-{view}.png": link.removeprefix("artifact://").removesuffix(".png") for view, link in answer["renders"].items()}
    assert drawn == {key: value for key, value in expected.items() if key.startswith(name + "-")}, drawn
    simulation = json.loads(Path(f".chora/runs/{answer['run']}/receipt.json").read_text())["simulation"]
    assert simulation == simulations[name], simulation
    chora("verify-receipt", f".chora/runs/{answer['run']}", "--trusted", "trusted.json", "--replay", code=code)
    print(name, "approved" if approved else "refused", "as expected, with the expected state hashes and pictures")
PY
