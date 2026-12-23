"""The gate for Praxis, over HTTP: only a genuine, approved receipt for this very layout passes."""

import asyncio
import base64
import contextlib
import json
import shutil
import socket
import ssl
import subprocess
import sys
import time
import urllib.error
import urllib.request

import pytest
from chora import gate
from chora.canonical import dumps, sha256
from chora.errors import ChoraError
from chora.receipt import run_checks
from chora.workspace import Workspace
from conftest import scenario
from test_receipt import build_hall, keys, render  # noqa: F401

USER, HOST = "u" * 32, "h" * 32


def layout(folder, scene, receipt_for, key, render=False, doc=None):  # noqa: F811
    """The files of a change: a scene, a scenario, and a run that may belong to another scene."""
    run_checks(receipt_for, scenario(), key=key, render=render).save(folder)
    files = {f"run/{p.relative_to(folder).as_posix()}": p.read_bytes() for p in folder.rglob("*") if p.is_file()}
    return files | {"layout/scene.json": scene.scene_json.encode(), "layout/scenario.json": dumps(doc or scenario()).encode()}


def request(contents, **changes):
    listed = [{"path": p, "sha256": sha256(d), "content_base64": base64.b64encode(d).decode()} for p, d in contents.items()]
    check = {"check_id": "spatial", "parameters": {"scene": "layout/scene.json", "scenario": "layout/scenario.json", "run": "run"}}
    return {"schema": "praxis.validation-request", "schema_version": 1, "process_id": "p", "attempt_id": "a/../1", "snapshot_id": "s", "check": check, "files": listed} | changes


def ask(tmp_path, trusted, change, **wrong):
    (tmp_path / "ws").mkdir(exist_ok=True)
    return gate.answer(Workspace(tmp_path / "ws"), json.dumps(request(change, **wrong)).encode(), trusted)


def test_verdicts(tmp_path, keys, render):  # noqa: F811
    key, trusted = keys
    good, bad = build_hall(), build_hall(3.4)
    fine = layout(tmp_path / "1", good, good, key)
    passed = ask(tmp_path, trusted, fine)
    assert passed["status"] == "pass" and passed["check_id"] == "spatial" and passed["attempt_id"] == "a/../1"
    assert not (tmp_path / "ws/.praxis").exists()

    refused = ask(tmp_path, trusted, layout(tmp_path / "2", bad, bad, key, render))
    assert (refused["status"], refused["reason"]) == ("fail", "chora.not_approved")
    (kept,) = (tmp_path / "ws/.praxis/quarantine").iterdir()
    assert json.loads(refused["stdout"])["quarantine"] == f".praxis/quarantine/{kept.name}"
    assert json.loads((kept / "receipt.json").read_text())["approved"] is False
    assert json.loads((kept / "reason.json").read_text()) == {"failed": ["min_clearance"]}
    if render:
        assert len(list((kept / "renders").glob("*.png"))) == 3

    def reason(files):
        answer = ask(tmp_path, trusted, files)
        assert answer["status"] == "fail"
        return answer["reason"]

    assert reason(layout(tmp_path / "3", bad, good, key)) == "chora.receipt.other_layout"
    assert reason(layout(tmp_path / "4", good, good, key, doc=scenario(seed=8))) == "chora.receipt.other_layout"
    assert reason(layout(tmp_path / "5", good, good, None)) == "chora.receipt.unsigned"
    assert reason({p: d for p, d in fine.items() if p != "run/receipt.json"}) == "chora.receipt.missing"
    assert reason({p: d for p, d in fine.items() if p != "layout/scene.json"}) == "chora.receipt.other_layout"
    assert reason({p: d for p, d in fine.items() if p != "run/report.json"}).startswith("chora.")
    lying = json.loads(fine["run/receipt.json"]) | {"sim_seed": 1}
    assert reason(fine | {"run/receipt.json": dumps(lying).encode()}) == "chora.receipt.signature"


def test_unusable_requests_get_no_verdict(tmp_path, keys):  # noqa: F811
    key, trusted = keys
    files = layout(tmp_path / "1", build_hall(), build_hall(), key)
    for wrong in ({"schema_version": 2}, {"files": [{"path": "../x", "sha256": sha256(b""), "content_base64": ""}]}, {"extra": 1}):
        with pytest.raises(ChoraError):
            ask(tmp_path, trusted, files, **wrong)
    altered = request(files)["files"]
    altered[0]["sha256"] = "0" * 64
    for listed in (altered, request(files)["files"] * 2):
        with pytest.raises(ChoraError):
            ask(tmp_path, trusted, files, files=listed)
    with pytest.raises(ChoraError):
        gate.answer(Workspace(tmp_path / "ws"), b"[" * 100000, trusted)


def port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@contextlib.contextmanager
def server(tmp_path, trusted, *options):
    tokens = tmp_path / "tokens.json"
    tokens.write_text(json.dumps({USER: {"client_id": "techne", "scopes": ["chora:use"]}, HOST: {"client_id": "praxis", "scopes": ["chora:validate"]}}))
    tokens.chmod(0o600)
    (tmp_path / "ws").mkdir(exist_ok=True)
    main, health = port(), port()
    argv = [sys.executable, "-m", "chora.cli", "--workspace", str(tmp_path / "ws"), "serve", "--port", str(main), "--health-port", str(health)]
    process = subprocess.Popen([*argv, "--tokens", str(tokens), "--trusted", str(trusted), *options])
    try:
        for _ in range(200):
            with contextlib.suppress(OSError):
                socket.create_connection(("127.0.0.1", main), 0.2).close()
                assert urllib.request.urlopen(f"http://127.0.0.1:{health}/healthz", timeout=2).read() == b"ok"
                break
            assert process.poll() is None, "the server stopped"
            time.sleep(0.1)
        yield main
    finally:
        process.terminate()
        process.wait(15)


def post(url, body, token=None, context=None):
    headers = {"Content-Type": "application/json"} | ({"Authorization": f"Bearer {token}"} if token else {})
    try:
        with urllib.request.urlopen(urllib.request.Request(url, body, headers), timeout=60, context=context) as reply:
            return reply.status, json.loads(reply.read())
    except urllib.error.HTTPError as exc:
        return exc.code, None


def test_only_known_callers(tmp_path, keys):  # noqa: F811
    key, trusted = keys
    body = json.dumps(request(layout(tmp_path / "1", build_hall(), build_hall(), key))).encode()
    with server(tmp_path, trusted) as main:
        url = f"http://127.0.0.1:{main}/v1/validate"
        assert post(url, body, HOST)[1]["status"] == "pass"
        assert [post(url, body, t)[0] for t in (None, "x" * 32, USER)] == [401, 401, 403]
        assert post(url, b"{}", HOST)[0] == 422
        assert post(f"http://127.0.0.1:{main}/mcp", b"{}", HOST)[0] == 403
        assert post(f"http://127.0.0.1:{main}/mcp", b"{}")[0] == 401
        (tmp_path / "tokens.json").write_text("{")
        assert post(url, body, HOST)[0] == 401


def test_beyond_localhost_needs_tokens_and_tls(tmp_path):
    argv = [sys.executable, "-m", "chora.cli", "--workspace", str(tmp_path), "serve", "--host", "0.0.0.0"]
    done = subprocess.run(argv, capture_output=True, timeout=30, check=False)
    assert done.returncode == 1 and b"serve.open" in done.stderr


@pytest.fixture
def pki(tmp_path):
    """A private CA with a certificate for the server and one for the caller."""
    if not shutil.which("openssl"):
        pytest.skip("needs openssl")

    def openssl(*argv):
        subprocess.run(["openssl", *argv], cwd=tmp_path, check=True, capture_output=True)

    new = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-days", "2"]
    openssl("req", "-x509", *new, "-keyout", "ca.key", "-out", "ca.crt", "-subj", "/CN=test-ca", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
    for name in ("server", "client"):
        openssl("req", "-x509", *new, "-keyout", f"{name}.key", "-out", f"{name}.crt", "-subj", f"/CN={name}", "-CA", "ca.crt", "-CAkey", "ca.key", "-addext", "subjectAltName=IP:127.0.0.1", "-addext", "basicConstraints=critical,CA:FALSE", "-addext", "keyUsage=critical,digitalSignature")
    return tmp_path


def tls_options(pki):
    return ("--tls-cert", str(pki / "server.crt"), "--tls-key", str(pki / "server.key"), "--tls-client-ca", str(pki / "ca.crt"))


def test_mutual_tls(tmp_path, keys, pki):  # noqa: F811
    key, trusted = keys
    body = json.dumps(request(layout(tmp_path / "1", build_hall(), build_hall(), key))).encode()
    with server(tmp_path, trusted, *tls_options(pki)) as main:
        url = f"https://127.0.0.1:{main}/v1/validate"
        stranger = ssl.create_default_context(cafile=pki / "ca.crt")
        with pytest.raises(OSError):
            post(url, body, HOST, stranger)
        stranger.load_cert_chain(pki / "client.crt", pki / "client.key")
        assert post(url, body, HOST, stranger)[1]["status"] == "pass"


def test_praxis_asks(tmp_path, keys, pki):  # noqa: F811
    """The real RemoteValidator of Praxis. Needs PYTHONPATH=<Praxis>/src."""
    pytest.importorskip("praxis.validators.remote")
    from praxis.host.app import build_host
    from praxis.host.config import parse_host_config
    from praxis.kernel.contracts import Check
    from praxis.validators.protocol import CheckStatus, ValidationInput

    key, trusted = keys
    good, bad = build_hall(), build_hall(3.4)
    check = Check("spatial", "chora", parameters=request({})["check"]["parameters"])

    def outcome(url, files):
        entry = {"name": "chora", "base_url": url, "path": "/v1/validate", "token_env": "TOKEN", "ca_file": str(pki / "ca.crt")}
        entry |= {"client_certfile": str(pki / "client.crt"), "client_keyfile": str(pki / "client.key")}
        client = {"id": "modulo", "token_sha256": sha256("c" * 40), "roles": ["submit", "read"]}
        host = build_host(parse_host_config({"data_dir": str(tmp_path / "data"), "executors": ["local"], "clients": [client], "validators": [entry]}), environ={"TOKEN": HOST})
        try:
            return asyncio.run(host.kernel.validators["chora"].validate(ValidationInput("p", "a", "s", tuple(files.items())), check))
        finally:
            host.close()

    fine = layout(tmp_path / "1", good, good, key)
    with server(tmp_path, trusted, *tls_options(pki)) as main:
        url = f"https://127.0.0.1:{main}"
        assert outcome(url, fine).status is CheckStatus.PASS
        refused = outcome(url, layout(tmp_path / "2", bad, bad, key))
        assert refused.status is CheckStatus.FAIL and refused.reason == "chora.not_approved"
        assert (tmp_path / "ws/.praxis/quarantine/a/receipt.json").is_file()
        borrowed = outcome(url, layout(tmp_path / "3", bad, good, key))
        assert borrowed.status is CheckStatus.FAIL and borrowed.reason == "chora.receipt.other_layout"
    assert outcome(url, fine).status is CheckStatus.UNAVAILABLE  # the server is gone
