"""``chora``: make signing keys and verify receipts offline."""

import argparse
import json
import os
import sys
from pathlib import Path

from chora.errors import ChoraError

REJECTED, INVALID = 3, 1  # exit codes: 0 means approved (or done), 3 checked but not approved, 1 refused


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="chora", description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)
    c = sub.add_parser("verify-receipt", help="verify a run folder offline")
    c.add_argument("run", type=Path)
    c.add_argument("--trusted", type=Path, default=os.environ.get("CHORA_TRUSTED_KEYS"), help="chora.trusted-keys-v1 file (default: $CHORA_TRUSTED_KEYS)")
    c.add_argument("--replay", action="store_true", help="also run all checks again and compare")
    c = sub.add_parser("keygen", help="make a signing key and print its trusted-keys file")
    c.add_argument("path", type=Path)
    return p


def _run(a: argparse.Namespace) -> int:
    if a.command == "keygen":
        from chora.receipt import new_key

        print(json.dumps({"schema": "chora.trusted-keys-v1", "keys": [new_key(a.path)]}, indent=2))
        return 0
    from chora.receipt import load_trusted, verify_run

    if a.trusted is None:
        raise ChoraError("key.missing", "give --trusted or set CHORA_TRUSTED_KEYS")
    receipt = verify_run(a.run, load_trusted(Path(a.trusted)), replay=a.replay)
    print(json.dumps({"valid": True, "approved": receipt["approved"], "scene_sha256": receipt["scene_sha256"]}))
    return 0 if receipt["approved"] else REJECTED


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
