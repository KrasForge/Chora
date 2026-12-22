"""``chora``: import a scene, check it, look into it, and verify receipts offline."""

import argparse
import json
import os
import shutil
import sys
from pathlib import Path

from chora import service
from chora.errors import ChoraError
from chora.workspace import Workspace

REJECTED, INVALID = 3, 1  # exit codes: 0 means approved (or done), 3 checked but not approved, 1 refused


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="chora", description=__doc__)
    p.add_argument("--workspace", type=Path, default=Path("."), help="folder for scenes, runs and artifacts (default: here)")
    sub = p.add_subparsers(dest="command", required=True)
    c = sub.add_parser("import-scene", help="build a scene from a chora.import-v1 manifest")
    c.add_argument("manifest")
    c = sub.add_parser("simulate", help="run every check and write a receipt")
    c.add_argument("scene", help="scene digest, 8 or more digits")
    c.add_argument("scenario", help="chora.scenario-v1 file in the workspace")
    c.add_argument("--evidence", help="folder with cited Noesis bundles and documents")
    c.add_argument("--key", default=os.environ.get("CHORA_SIGNING_KEY"), help="Ed25519 private key (default: $CHORA_SIGNING_KEY)")
    c.add_argument("--no-render", action="store_true", help="leave the pictures out, e.g. where EGL is missing")
    c.add_argument("--out", type=Path, help="also copy the run to this new folder")
    c = sub.add_parser("rewind", help="show one tick of the evacuation")
    c.add_argument("scene")
    c.add_argument("scenario")
    c.add_argument("tick", type=int)
    c = sub.add_parser("render", help="draw one floor")
    c.add_argument("scene")
    c.add_argument("--view", choices=["plan", "isometric"], default="plan")
    c.add_argument("--floor")
    c = sub.add_parser("verify-receipt", help="verify a run folder offline")
    c.add_argument("run", type=Path)
    c.add_argument("--trusted", type=Path, default=os.environ.get("CHORA_TRUSTED_KEYS"), help="chora.trusted-keys-v1 file (default: $CHORA_TRUSTED_KEYS)")
    c.add_argument("--replay", action="store_true", help="also run all checks again and compare")
    c = sub.add_parser("review-card", help="write a review card comparing two runs")
    c.add_argument("baseline")
    c.add_argument("proposal")
    c.add_argument("out", type=Path)
    c = sub.add_parser("keygen", help="make a signing key and print its trusted-keys file")
    c.add_argument("path", type=Path)
    c = sub.add_parser("serve", help="start the MCP server, and the endpoint for Praxis if there are trusted keys")
    c.add_argument("--host", default="127.0.0.1", help="beyond localhost, --tokens and the --tls options are required")
    c.add_argument("--port", type=int, default=8200)
    c.add_argument("--health-port", type=int, help="also answer /healthz here, without TLS")
    c.add_argument("--tokens", type=Path, help="who may call: {token: {client_id, scopes}}")
    c.add_argument("--tls-cert", type=Path)
    c.add_argument("--tls-key", type=Path)
    c.add_argument("--tls-client-ca", type=Path, help="callers must show a certificate of this CA")
    c.add_argument("--trusted", type=Path, default=os.environ.get("CHORA_TRUSTED_KEYS"), help="keys that POST /v1/validate accepts (default: $CHORA_TRUSTED_KEYS)")
    return p


def _run(a: argparse.Namespace) -> int:
    if a.command == "keygen":
        from chora.receipt import new_key

        print(json.dumps({"schema": "chora.trusted-keys-v1", "keys": [new_key(a.path)]}, indent=2))
        return 0
    if a.command == "verify-receipt":
        from chora.receipt import load_trusted, verify_run

        if a.trusted is None:
            raise ChoraError("key.missing", "give --trusted or set CHORA_TRUSTED_KEYS")
        receipt = verify_run(a.run, load_trusted(Path(a.trusted)), replay=a.replay)
        print(json.dumps({"valid": True, "approved": receipt["approved"], "scene_sha256": receipt["scene_sha256"]}))
        return 0 if receipt["approved"] else REJECTED
    ws = Workspace(a.workspace)
    if a.command == "serve":
        from chora.mcp.server import Tls, serve

        files = (a.tls_cert, a.tls_key, a.tls_client_ca)
        if any(files) and not all(files):
            raise ChoraError("serve.tls", "--tls-cert, --tls-key and --tls-client-ca go together")
        tls = Tls(*files) if all(files) else None
        serve(ws.root, a.host, a.port, tokens=a.tokens, tls=tls, trusted=Path(a.trusted) if a.trusted else None, health_port=a.health_port)
        return 0
    if a.command == "review-card":
        from chora.modulo import write_card

        write_card(ws.run(a.baseline), ws.run(a.proposal), a.out)
        print(a.out / "card.md")
        return 0
    if a.command == "import-scene":
        answer = service.import_scene(ws, a.manifest)
    elif a.command == "rewind":
        answer = service.rewind(ws, a.scene, a.scenario, a.tick)
    elif a.command == "render":
        answer = service.render(ws, a.scene, a.view, a.floor)
    else:
        if a.out and a.out.exists():
            raise ChoraError("file.exists", f"{a.out} exists already")
        answer = service.simulate(ws, a.scene, a.scenario, a.evidence, a.key, not a.no_render)
        run = json.loads(answer)
        if a.out:
            shutil.copytree(ws.path(f".chora/runs/{run['run']}"), a.out)
        print(answer)
        return 0 if run["approved"] else REJECTED
    print(answer)
    return 0


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    try:
        return _run(args)
    except ChoraError as exc:
        print(json.dumps({"ok": False, "approved": False, "error": exc.code, "detail": exc.detail}), file=sys.stderr)
    except OSError as exc:
        print(json.dumps({"ok": False, "approved": False, "error": "file.error", "detail": f"{exc.filename}: {exc.strerror}"}), file=sys.stderr)
    return INVALID


if __name__ == "__main__":
    sys.exit(main())
