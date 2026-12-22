"""Signing and offline verification of receipts and the run folders that hold them.

A run folder has ``receipt.json``, ``report.json``, ``scenario.json``, ``scene/``, ``renders/`` and,
when limits are cited, ``evidence/``.
"""

import base64
import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import (
    Ed25519PrivateKey,
    Ed25519PublicKey,
)

from chora import schema, verify
from chora.bundle import SceneBundle, read_file
from chora.canonical import digest, dumps, loads, sha256
from chora.errors import ChoraError
from chora.evidence import EvidenceStore

_RAW = (serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def new_key(path: Path) -> dict[str, str]:
    """Writes a private key readable by its owner only, and returns the entry for the trusted-keys file."""
    key = Ed25519PrivateKey.generate()
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as f:
        f.write(pem)
    return public_entry(key)


def public_entry(key: Ed25519PrivateKey) -> dict[str, str]:
    raw = key.public_key().public_bytes(*_RAW)
    return {"key_id": sha256(raw), "public_key": base64.b64encode(raw).decode()}


def load_key(path: Path) -> Ed25519PrivateKey:
    try:
        key = serialization.load_pem_private_key(read_file(path, 65536), password=None)
    except (ValueError, TypeError):
        raise ChoraError("key.invalid", f"{path.name} is not an unencrypted PEM private key") from None
    if not isinstance(key, Ed25519PrivateKey):
        raise ChoraError("key.invalid", "receipts are signed with Ed25519 keys")
    return key


def load_trusted(path: Path) -> dict[str, Ed25519PublicKey]:
    doc = loads(read_file(path))
    schema.check("chora.trusted-keys-v1", doc)
    keys = {}
    for entry in doc["keys"]:
        raw = base64.b64decode(entry["public_key"], validate=True)
        if sha256(raw) != entry["key_id"]:
            raise ChoraError("key.invalid", f"key_id {entry['key_id'][:16]} does not belong to its key")
        keys[entry["key_id"]] = Ed25519PublicKey.from_public_bytes(raw)
    return keys


def sign(body: dict[str, Any], key: Ed25519PrivateKey) -> dict[str, Any]:
    value = base64.b64encode(key.sign(dumps(body).encode())).decode()
    return body | {"signature": {"alg": "ed25519", "key_id": public_entry(key)["key_id"], "value": value}}


def check_signature(receipt: dict[str, Any], trusted: dict[str, Ed25519PublicKey]) -> None:
    schema.check("chora.receipt-v1", receipt)
    signature = receipt.get("signature")
    if signature is None:
        raise ChoraError("receipt.unsigned", "the receipt has no signature")
    key = trusted.get(signature["key_id"])
    if key is None:
        raise ChoraError("receipt.untrusted", f"key {signature['key_id'][:16]} is not in the trusted keys")
    unsigned = {k: v for k, v in receipt.items() if k != "signature"}
    try:
        key.verify(base64.b64decode(signature["value"]), dumps(unsigned).encode())
    except InvalidSignature:
        raise ChoraError("receipt.signature", "the signature does not match the receipt") from None


@dataclass(frozen=True)
class Run:
    receipt: dict[str, Any]
    report: dict[str, Any]
    bundle: SceneBundle
    scenario: dict[str, Any]
    images: dict[str, bytes] = field(default_factory=dict)  # by PNG digest

    def save(self, folder: Path, evidence: EvidenceStore | None = None) -> None:
        (folder / "renders").mkdir(parents=True, exist_ok=True)
        self.bundle.save(folder / "scene")
        (folder / "scenario.json").write_text(dumps(self.scenario), encoding="utf-8")
        (folder / "report.json").write_text(dumps(self.report), encoding="utf-8")
        for name, png in self.images.items():
            (folder / "renders" / f"{name}.png").write_bytes(png)
        if evidence:
            evidence.copy_cited(list(self.scenario["assertions"].values()), folder / "evidence")
        (folder / "receipt.json").write_text(dumps(self.receipt), encoding="utf-8")  # last: its presence means complete


def run_checks(bundle: SceneBundle, scenario: dict[str, Any], *, evidence: EvidenceStore | None = None, key: Ed25519PrivateKey | None = None, render: bool = True) -> Run:
    verify.check_scenario(scenario)
    report, session = verify.measure(bundle, scenario, evidence)
    predicates, _, _ = verify.judge(scenario, report)
    drawn = verify.pictures(bundle, report, predicates, session) if render else []
    receipt = verify.body(bundle, scenario, report, [meta for meta, _ in drawn])
    if key:
        receipt = sign(receipt, key)
    return Run(receipt, report, bundle, scenario, {meta["png_sha256"]: png for meta, png in drawn})


def load_run(folder: Path) -> Run:
    receipt = loads(read_file(folder / "receipt.json"))
    schema.check("chora.receipt-v1", receipt)
    images = {r["png_sha256"]: read_file(folder / "renders" / f"{r['png_sha256']}.png") for r in receipt["renders"]}
    scenario, report = loads(read_file(folder / "scenario.json")), loads(read_file(folder / "report.json"))
    return Run(receipt, report, SceneBundle.load(folder / "scene"), scenario, images)


def verify_run(folder: Path, trusted: dict[str, Ed25519PublicKey], *, replay: bool = False) -> dict[str, Any]:
    """Checks the signature and every file behind it. Raises on the first thing that does not hold;
    otherwise returns the receipt, whose ``approved`` may still be false."""
    run = load_run(folder)
    r = run.receipt
    check_signature(r, trusted)
    verify.check_scenario(run.scenario)
    for name, actual in (("scene_sha256", run.bundle.sha256), ("scenario_sha256", digest(run.scenario)), ("report_sha256", digest(run.report))):
        if r[name] != actual:
            raise ChoraError("receipt.artifact", f"{name} does not match the file")
    for name, png in run.images.items():
        if sha256(png) != name:
            raise ChoraError("receipt.artifact", f"render {name[:16]} does not match its digest")
    cited = [t for t in run.scenario["assertions"].values() if t["kind"] == "regulatory"]
    if cited and r["approved"]:  # a failed receipt may exist precisely because a citation is broken
        store = EvidenceStore(folder / "evidence")
        for threshold in cited:
            store.verify(threshold)
    expected = verify.body(run.bundle, run.scenario, run.report, r["renders"])
    for name in ("predicates", "not_configured", "approved", "simulation", "sim_seed", "scope"):
        if r[name] != expected[name]:
            raise ChoraError("receipt.verdict", f"'{name}' does not follow from the report")
    if replay:
        if r["engine"] != expected["engine"]:
            raise ChoraError("replay.engine", f"the receipt was made by {r['engine']}, this is {expected['engine']}")
        store = EvidenceStore(folder / "evidence") if cited else None
        report, _ = verify.measure(run.bundle, run.scenario, store)
        if digest(report) != r["report_sha256"]:
            raise ChoraError("replay.differs", "running the checks again gives another report")
    return r
