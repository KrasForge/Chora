"""Ed25519 keys and signatures over canonical JSON."""

import base64
import os
from pathlib import Path
from typing import Any

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

from chora import schema
from chora.canonical import dumps, sha256
from chora.errors import ChoraError
from chora.files import read_bytes, read_json

_RAW = (serialization.Encoding.Raw, serialization.PublicFormat.Raw)
Trusted = dict[str, Ed25519PublicKey]


def new_key(path: Path) -> dict[str, str]:
    """Writes a private key readable by its owner only, and returns the entry for the trusted-keys file."""
    key = Ed25519PrivateKey.generate()
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    try:
        with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as f:
            f.write(pem)
    except FileExistsError:
        raise ChoraError("key.exists", f"{path.name} exists already") from None
    return public_entry(key)


def public_entry(key: Ed25519PrivateKey) -> dict[str, str]:
    raw = key.public_key().public_bytes(*_RAW)
    return {"key_id": sha256(raw), "public_key": base64.b64encode(raw).decode()}


def load_key(path: Path) -> Ed25519PrivateKey:
    try:
        key = serialization.load_pem_private_key(read_bytes(path, 65536), password=None)
    except (ValueError, TypeError):
        raise ChoraError("key.invalid", f"{path.name} is not an unencrypted PEM private key") from None
    if not isinstance(key, Ed25519PrivateKey):
        raise ChoraError("key.invalid", "receipts are signed with Ed25519 keys")
    return key


def load_trusted(path: Path) -> Trusted:
    doc = read_json(path)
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


def check_signature(document: dict[str, Any], trusted: Trusted) -> None:
    signature = document.get("signature")
    if signature is None:
        raise ChoraError("receipt.unsigned", "the receipt has no signature")
    key = trusted.get(signature["key_id"])
    if key is None:
        raise ChoraError("receipt.untrusted", f"key {signature['key_id'][:16]} is not in the trusted keys")
    unsigned = {k: v for k, v in document.items() if k != "signature"}
    try:
        key.verify(base64.b64decode(signature["value"]), dumps(unsigned).encode())
    except InvalidSignature:
        raise ChoraError("receipt.signature", "the signature does not match the receipt") from None
