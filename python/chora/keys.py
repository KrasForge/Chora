"""Ed25519 keys and signatures over canonical JSON."""

import base64
import binascii
import os
import re
from collections.abc import Mapping
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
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
_UTC_RE = re.compile(r"^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d{1,9}))?(?:Z|\+00:00)$")


@dataclass(frozen=True)
class TrustedKey:
    public_key: Ed25519PublicKey
    retired_valid_until: datetime | None = None
    retired_valid_until_raw: str | None = None
    _retired_sub_us_ns: int = 0


Trusted = dict[str, TrustedKey]


def _parse_utc(value: Any, code: str, label: str) -> tuple[datetime, int]:
    if not isinstance(value, str):
        raise ChoraError(code, f"{label} must be an ISO-8601 UTC timestamp string")
    match = _UTC_RE.match(value)
    if match is None:
        raise ChoraError(code, f"{label} must be an ISO-8601 UTC timestamp (Z or +00:00)")
    year, month, day, hour, minute, second, frac = match.groups()
    ns = int(frac.ljust(9, "0")) if frac else 0
    try:
        dt = datetime(int(year), int(month), int(day), int(hour), int(minute), int(second), ns // 1000, tzinfo=UTC)
    except ValueError:
        raise ChoraError(code, f"{label} is not a valid calendar date or time") from None
    return dt, ns % 1000


def _utc_now() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def _payload(unsigned: dict[str, Any], signed_at: str | None) -> bytes:
    if signed_at is None:
        return dumps(unsigned).encode()
    if "signed_at" in unsigned:
        raise ChoraError("receipt.signature", "unsigned receipt body must not contain signed_at")
    return dumps(unsigned | {"signed_at": signed_at}).encode()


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


def public_entry(key: Ed25519PrivateKey, *, retired_valid_until: str | None = None) -> dict[str, str]:
    raw = key.public_key().public_bytes(*_RAW)
    entry = {"key_id": sha256(raw), "public_key": base64.b64encode(raw).decode()}
    if retired_valid_until is not None:
        _parse_utc(retired_valid_until, "key.invalid", "retired_valid_until")
        entry["retired_valid_until"] = retired_valid_until
    return entry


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
    keys: Trusted = {}
    for entry in doc["keys"]:
        key_id = entry["key_id"]
        if key_id in keys:
            raise ChoraError("key.invalid", f"duplicate key_id {key_id[:16]} in trusted keys")
        raw = base64.b64decode(entry["public_key"], validate=True)
        if sha256(raw) != key_id:
            raise ChoraError("key.invalid", f"key_id {key_id[:16]} does not belong to its key")
        retired_raw = entry.get("retired_valid_until")
        if retired_raw is not None:
            retired_dt, retired_sub_us_ns = _parse_utc(retired_raw, "key.invalid", f"key {key_id[:16]} retired_valid_until")
        else:
            retired_dt, retired_sub_us_ns = None, 0
        keys[key_id] = TrustedKey(Ed25519PublicKey.from_public_bytes(raw), retired_dt, retired_raw, retired_sub_us_ns)
    return keys


def sign(body: dict[str, Any], key: Ed25519PrivateKey, *, signed_at: str | datetime | None = None) -> dict[str, Any]:
    if signed_at is None:
        stamp = _utc_now()
    elif isinstance(signed_at, datetime):
        if signed_at.tzinfo is None or signed_at.utcoffset() != timedelta(0):
            raise ChoraError("receipt.signature", "signed_at must be a UTC datetime")
        stamp = signed_at.strftime("%Y-%m-%dT%H:%M:%SZ") if signed_at.microsecond == 0 else signed_at.strftime("%Y-%m-%dT%H:%M:%S.%fZ")
    else:
        _parse_utc(signed_at, "receipt.signature", "signed_at")
        stamp = signed_at
    value = base64.b64encode(key.sign(_payload(body, stamp))).decode()
    return body | {"signature": {"alg": "ed25519", "key_id": public_entry(key)["key_id"], "signed_at": stamp, "value": value}}


def check_signature(document: dict[str, Any], trusted: Mapping[str, TrustedKey | Ed25519PublicKey]) -> None:
    signature = document.get("signature")
    if signature is None:
        raise ChoraError("receipt.unsigned", "the receipt has no signature")
    if not isinstance(signature, dict) or signature.get("alg") != "ed25519" or not isinstance(signature.get("key_id"), str) or not isinstance(signature.get("value"), str):
        raise ChoraError("receipt.signature", "the signature is malformed")
    key_id = signature["key_id"]
    entry = trusted.get(key_id)
    if entry is None:
        raise ChoraError("receipt.untrusted", f"key {key_id[:16]} is not in the trusted keys")
    if isinstance(entry, TrustedKey):
        key, retired_dt, retired_raw, retired_sub_us_ns = entry.public_key, entry.retired_valid_until, entry.retired_valid_until_raw, entry._retired_sub_us_ns
    else:
        key, retired_dt, retired_raw, retired_sub_us_ns = entry, None, None, 0
    signed_at_raw = signature.get("signed_at")
    signed_at = _parse_utc(signed_at_raw, "receipt.signature", "signed_at") if signed_at_raw is not None else None
    unsigned = {k: v for k, v in document.items() if k != "signature"}
    try:
        raw_sig = base64.b64decode(signature["value"], validate=True)
        key.verify(raw_sig, _payload(unsigned, signed_at_raw))
    except (InvalidSignature, binascii.Error, ValueError):
        raise ChoraError("receipt.signature", "the signature does not match the receipt") from None
    if retired_dt is not None:
        if retired_dt.tzinfo is None or retired_dt.utcoffset() != timedelta(0):
            raise ChoraError("key.invalid", f"key {key_id[:16]} retired_valid_until must be UTC")
        if signed_at is None:
            raise ChoraError("receipt.retired", f"key {key_id[:16]} is retired; receipt has no signed_at timestamp")
        if signed_at > (retired_dt, retired_sub_us_ns):
            cutoff = retired_raw or retired_dt.strftime("%Y-%m-%dT%H:%M:%SZ")
            raise ChoraError("receipt.retired", f"key {key_id[:16]} was retired at {cutoff}; receipt was signed at {signed_at_raw}")
