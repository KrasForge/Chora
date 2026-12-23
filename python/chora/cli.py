"""The command ``chora``. Results go to standard output as JSON. Status 0: done and approved. 1: not
approved. 2: refused, with a code and a reason."""

import argparse
import json
import sys
from pathlib import Path
from typing import Any

from chora.errors import ChoraError


def _show(value: Any) -> None:
    print(json.dumps(value, indent=2, ensure_ascii=False))


def _validate(a: argparse.Namespace) -> int:
    from chora.files import read_document
    from chora.model import validate

    report = validate(read_document(a.model))
    _show(report)
    return 0 if report["start"]["status"] == "OK" and not any(w["code"] == "STEP_TOO_LARGE" for w in report["warnings"]) else 1


def _sweep(a: argparse.Namespace) -> int:
    from chora.files import read_document
    from chora.keys import load_key
    from chora.sweep import run_sweep

    run = run_sweep(read_document(a.model), read_document(a.sweep), load_key(a.key) if a.key else None, a.threads)
    run.save(a.out)
    _show(run.receipt)
    return 0 if run.receipt["approved"] else 1


def _verify(a: argparse.Namespace) -> int:
    from chora.keys import load_trusted
    from chora.sweep import verify_run

    receipt = verify_run(a.run, load_trusted(a.trusted), replay=not a.no_replay, workers=a.threads)
    _show({"valid": True, "replayed": not a.no_replay, "approved": receipt["approved"], "key_id": receipt["signature"]["key_id"]})
    return 0 if receipt["approved"] else 1


def _keygen(a: argparse.Namespace) -> int:
    from chora.keys import new_key

    _show({"schema": "chora.trusted-keys-v1", "keys": [new_key(a.path)]})
    return 0


def _hunt(a: argparse.Namespace) -> int:
    from chora.bridges.audit_econ import hunt
    from chora.files import read_document
    from chora.keys import load_key

    finding = hunt(read_document(a.market), a.out, a.project, load_key(a.key) if a.key else None, a.runs)
    _show(finding)
    return 0 if finding["status"] == "none" else 1


def _workers(a: argparse.Namespace) -> int:
    from chora.bridges.praxis_queue import predict
    from chora.files import read_document
    from chora.keys import load_key

    verdict, run = predict(read_document(a.workers), load_key(a.key) if a.key else None, a.runs)
    if a.out:
        run.save(a.out)
    _show(verdict)
    return 0 if verdict["accepted"] else 1


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="chora", description="Simulates dynamical systems so that every result can be repeated bit for bit.")
    sub = p.add_subparsers(dest="command", required=True)

    c = sub.add_parser("validate", help="check a model's units, names, ledgers and step size")
    c.add_argument("model", type=Path, help="chora.model-v2 in JSON or TOML")
    c.set_defaults(run_command=_validate)

    c = sub.add_parser("sweep", help="run a model for many seeds and parameters, and explain the first failure")
    c.add_argument("model", type=Path)
    c.add_argument("sweep", type=Path, help="chora.sweep-v2 in JSON or TOML")
    c.add_argument("--out", type=Path, required=True, help="folder for the receipt, the results and the trace")
    c.add_argument("--key", type=Path, help="private key that signs the receipt")
    c.add_argument("--threads", type=int, help="default: CHORA_THREADS, or 3")
    c.set_defaults(run_command=_sweep)

    c = sub.add_parser("verify-receipt", help="check a sweep's receipt and files, and run it again")
    c.add_argument("run", type=Path, help="folder that chora sweep wrote")
    c.add_argument("--trusted", type=Path, required=True, help="chora.trusted-keys-v1")
    c.add_argument("--no-replay", action="store_true", help="only check the signature and the files")
    c.add_argument("--threads", type=int)
    c.set_defaults(run_command=_verify)

    c = sub.add_parser("keygen", help="make a signing key and print the entry for the trusted keys")
    c.add_argument("path", type=Path)
    c.set_defaults(run_command=_keygen)

    c = sub.add_parser("hunt-econ", help="look for bad debt in a lending market, and reproduce it with Foundry")
    c.add_argument("market", type=Path, help="chora.market-v1")
    c.add_argument("--out", type=Path, required=True)
    c.add_argument("--project", type=Path, help="Foundry project; the generated test is written to its folder test/ and run")
    c.add_argument("--runs", type=int, default=4000)
    c.add_argument("--key", type=Path)
    c.set_defaults(run_command=_hunt)

    c = sub.add_parser("check-workers", help="predict OOM cascades, retry storms and deadlocks of a worker pool")
    c.add_argument("workers", type=Path, help="chora.workers-v1")
    c.add_argument("--out", type=Path, help="folder for the run")
    c.add_argument("--runs", type=int, default=500)
    c.add_argument("--key", type=Path)
    c.set_defaults(run_command=_workers)
    return p


def main(argv: list[str] | None = None) -> int:
    a = parser().parse_args(argv)
    try:
        return a.run_command(a)
    except ChoraError as exc:
        print(json.dumps({"error": exc.code, "detail": exc.detail}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
