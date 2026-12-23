import json
import shutil
import subprocess
import sys

import pytest
from chora import native, verify
from chora.canonical import dumps, loads, sha256
from chora.errors import ChoraError
from chora.evidence import _IDENTITY, EvidenceStore, _tag, threshold_from
from chora.ingest.build import build
from chora.modulo import _show, card, markdown, write_card
from chora.receipt import load_key, load_trusted, new_key, run_checks, sign, verify_run
from chora.units import length, mentions, milliseconds, ppm
from conftest import manifest, scenario


@pytest.fixture(scope="session")
def render():
    try:
        from chora import _engine

        _engine.render('{"schema":"chora.scene-v1","floors":[]}', {}, "{}")
    except ValueError:
        pass
    try:
        native.render(build_hall(), {"view": "plan", "floor": "L0", "width": 200, "height": 200, "title": ""})
    except ChoraError as exc:
        if exc.code == "render.unavailable":
            return False
        raise
    return True


_hall = {}


def build_hall(cabinet=6.0):
    import tempfile
    from pathlib import Path

    if cabinet not in _hall:
        with tempfile.TemporaryDirectory() as tmp:
            _hall[cabinet] = build(manifest(Path(tmp) / "in", cabinet))
    return _hall[cabinet]


@pytest.fixture
def keys(tmp_path):
    entry = new_key(tmp_path / "key.pem")
    trusted = tmp_path / "trusted.json"
    trusted.write_text(json.dumps({"schema": "chora.trusted-keys-v1", "keys": [entry]}))
    return load_key(tmp_path / "key.pem"), trusted


def failing(run):
    return {p["name"]: p["status"] for p in run.receipt["predicates"] if p["status"] != "pass"}


def code_of(fn, *args, **kwargs):
    with pytest.raises(ChoraError) as caught:
        fn(*args, **kwargs)
    return caught.value.code


def test_good_layout_is_approved_and_verifies_offline(tmp_path, keys, render):
    key, trusted = keys
    run = run_checks(build_hall(), scenario(), key=key, render=render)
    assert run.receipt["approved"], run.receipt["predicates"]
    assert run.receipt["not_configured"] == ["min_sightline_coverage"]
    run.save(tmp_path / "run")
    argv = [sys.executable, "-m", "chora.cli", "verify-receipt", str(tmp_path / "run"), "--trusted", str(trusted), "--replay"]
    if shutil.which("unshare") and subprocess.run(["unshare", "-rn", "true"], check=False).returncode == 0:
        argv = ["unshare", "-rn", *argv]
    done = subprocess.run(argv, capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stderr
    again = run_checks(build_hall(), scenario(), key=key, render=render)
    assert dumps(again.receipt) == dumps(run.receipt)


def test_cabinet_in_the_aisle_is_rejected(keys, render):
    run = run_checks(build_hall(3.4), scenario(), key=keys[0], render=render)
    assert not run.receipt["approved"] and failing(run) == {"min_clearance": "fail"}
    p = run.receipt["predicates"][1]
    assert p["measured"] == 7500 and p["limit"] == 10000 and "cabinet" in p["ids"]


def altered(value, path=()):
    """Every leaf of a document, each with a changed value."""
    if isinstance(value, dict):
        for k, v in value.items():
            yield from altered(v, (*path, k))
    elif isinstance(value, list) and value:
        for i, v in enumerate(value):
            yield from altered(v, (*path, i))
    else:
        if isinstance(value, bool):
            new = not value
        elif isinstance(value, int):
            new = value + 1
        elif isinstance(value, str) and value:
            new = value[:-1] + ("0" if value[-1] != "0" else "1")
        else:
            new = "x"
        yield path, new


def test_any_change_is_detected(tmp_path, keys, render):
    key, trusted_file = keys
    trusted = load_trusted(trusted_file)
    folder = tmp_path / "run"
    run_checks(build_hall(), scenario(), key=key, render=render).save(folder)
    verify_run(folder, trusted)
    original = (folder / "receipt.json").read_text()
    changes = list(altered(json.loads(original)))
    assert len(changes) > 40
    for path, new in changes:
        doc = json.loads(original)
        target = doc
        for step in path[:-1]:
            target = target[step]
        target[path[-1]] = new
        (folder / "receipt.json").write_text(dumps(doc))
        with pytest.raises(ChoraError):
            verify_run(folder, trusted)
    (folder / "receipt.json").write_text(original)
    for file in sorted(p for p in folder.rglob("*") if p.is_file() and p.name != "receipt.json"):
        data = file.read_bytes()
        at = len(data) // 2
        file.write_bytes(data[:at] + bytes([data[at] ^ 1]) + data[at + 1 :])
        with pytest.raises(ChoraError):
            verify_run(folder, trusted)
        file.write_bytes(data)
    verify_run(folder, trusted)


def test_a_signature_cannot_vouch_for_a_wrong_verdict(tmp_path, keys):
    key, trusted_file = keys
    trusted = load_trusted(trusted_file)
    run = run_checks(build_hall(3.4), scenario(), key=key, render=False)
    run.save(tmp_path / "run")
    lie = {k: v for k, v in run.receipt.items() if k != "signature"} | {"approved": True}
    (tmp_path / "run/receipt.json").write_text(dumps(sign(lie, key)))
    assert code_of(verify_run, tmp_path / "run", trusted) == "receipt.verdict"
    honest = {k: v for k, v in run.receipt.items() if k != "signature"}
    (tmp_path / "run/receipt.json").write_text(dumps(honest))
    assert code_of(verify_run, tmp_path / "run", trusted) == "receipt.unsigned"
    new_key(tmp_path / "other.pem")
    (tmp_path / "run/receipt.json").write_text(dumps(sign(honest, load_key(tmp_path / "other.pem"))))
    assert code_of(verify_run, tmp_path / "run", trusted) == "receipt.untrusted"


def test_sabotage_fails_closed():
    good = build_hall()
    scene = json.loads(good.scene_json)
    for d in scene["doors"]:
        d["state"] = "locked"
    from chora.ingest.build import seal

    locked = seal(scene, dict(good.geometry))
    run = run_checks(locked, scenario(), render=False)
    assert not run.receipt["approved"]
    assert {"no_stranded_areas", "min_clearance", "max_evacuation"} <= failing(run).keys()
    assert run.receipt["predicates"][2]["measured"] is None

    late = scenario()
    late["assertions"]["max_evacuation"] = {"value": "3", "unit": "s", "kind": "project"}
    assert failing(run_checks(good, late, render=False)) == {"max_evacuation": "fail"}
    cut = run_checks(good, scenario(max_ticks=20), render=False)
    assert failing(cut) == {"max_evacuation": "fail"}  # people still inside when time runs out
    crowded = scenario()
    crowded["groups"][0]["count"] = 5000
    assert set(failing(run_checks(good, crowded, render=False)).values()) == {"error"}
    jam = scenario(perturbations=[{"tick": 1, "kind": "jam_door", "target": d["id"]} for d in good.scene["doors"]])
    assert "no_stranded_areas" in failing(run_checks(good, jam, render=False))


def test_sightlines():
    camera = {"id": "cam", "floor": "L0", "at": [2000, 2000, 28000], "yaw_mdeg": 45000, "pitch_mdeg": -15000, "fov_mdeg": 100000, "vfov_mdeg": 90000, "range": 200000}
    s = scenario(sensing={"cell": 2500, "target_height": 10000, "sensors": [camera]})
    s["assertions"]["min_sightline_coverage"] = {"value": "95", "unit": "percent", "kind": "project"}
    run = run_checks(build_hall(), s, render=False)
    assert failing(run) == {"min_sightline_coverage": "fail"} and run.receipt["not_configured"] == []
    s["assertions"]["min_sightline_coverage"]["value"] = "20"
    assert run_checks(build_hall(), s, render=False).receipt["approved"]
    camera["floor"] = "nowhere"
    assert failing(run_checks(build_hall(), s, render=False)) == {"min_sightline_coverage": "error"}
    del s["sensing"]
    assert code_of(run_checks, build_hall(), s, render=False) == "schema.invalid"


def test_units():
    assert length("1.00", "m") == 10000 and length("36", "in") == 9144 and length("0.00001", "m") == 1  # rounded up
    assert milliseconds("2.5", "min") == 150000 and ppm("80", "percent") == 800000
    assert mentions("at least 0,90 m wide", "0.9", "m") and mentions("36 inches minimum", "36", "in")
    assert not mentions("at least 10.90 m wide", "0.9", "m") and not mentions("0.90 mm", "0.9", "m")
    assert code_of(length, "1", "s") == "threshold.unit" and code_of(length, "1e3", "m") == "threshold.value"


# ---- citations. The document is made up for these tests and quotes no real standard. ----

TEXT = "EXAMPLE RULES (fictional)\n\n4.2 Every escape route shall have a clear width of at least 1.00 m.\n"
QUOTE = "a clear width of at least 1.00 m"


def evidence(folder, text=TEXT, value="1.00", **changes):
    start = TEXT.index(QUOTE)
    locator = {"cited": True, "document_id": "example-rules", "doc_sha256": sha256(TEXT), "char_start": start, "char_end": start + len(QUOTE)}
    obj = {"id": "ev-1", "type": "evidence", "payload": {"locator": locator, "quote": QUOTE, "jurisdiction": "Example Town", "edition": "2026"} | changes, "references": []}
    obj["sha256"] = _tag(obj)
    bundle = {
        "contract": "noesis-evidence-bundle-v1", "created_at_ms": 0, "operation": {"type": "example"}, "roots": ["ev-1"], "external_references": [],
        "completeness": {"status": "complete"}, "manifest": {"entries": [{"id": "ev-1", "sha256": obj["sha256"]}]}, "objects": [obj],
    }  # fmt: skip
    bundle["bundle_id"] = _tag({k: bundle[k] for k in _IDENTITY})
    (folder / "bundles").mkdir(parents=True)
    (folder / "documents").mkdir()
    (folder / "bundles" / "b.json").write_text(json.dumps(bundle))
    (folder / "documents" / f"{sha256(TEXT)}.txt").write_text(text)
    return bundle


def test_cited_threshold_is_carried_into_the_receipt(tmp_path, keys):
    key, trusted_file = keys
    s = scenario()
    s["assertions"]["min_clearance"] = threshold_from(evidence(tmp_path / "ev"), "ev-1", "1.00", "m")
    store = EvidenceStore(tmp_path / "ev")
    run = run_checks(build_hall(), s, evidence=store, key=key, render=False)
    assert run.receipt["approved"]
    cited = run.receipt["predicates"][1]["threshold"]["citation"]
    assert TEXT[cited["char_start"] : cited["char_end"]] == QUOTE and cited["doc_sha256"] == sha256(TEXT)
    run.save(tmp_path / "run", store)
    assert verify_run(tmp_path / "run", load_trusted(trusted_file), replay=True)["approved"]
    shutil.rmtree(tmp_path / "run/evidence/documents")
    assert code_of(verify_run, tmp_path / "run", load_trusted(trusted_file)) == "citation.document_missing"
    assert failing(run_checks(build_hall(), s, render=False)) == {"min_clearance": "error"}  # no evidence given


def test_broken_citations_fail(tmp_path):
    s = scenario()
    good = threshold_from(evidence(tmp_path / "ev"), "ev-1", "1.00", "m")
    store = EvidenceStore(tmp_path / "ev")
    c = good["citation"]
    cases = [
        (good | {"value": "0.80"}, "citation.value"),
        (good | {"unit": "cm"}, "citation.value"),
        (good | {"citation": c | {"char_start": c["char_start"] - 1}}, "citation.mismatch"),
        (good | {"citation": c | {"doc_sha256": "0" * 64}}, "citation.mismatch"),
        (good | {"citation": c | {"edition": "2020"}}, "citation.mismatch"),
        (good | {"citation": c | {"bundle_id": "sha256:" + "0" * 64}}, "citation.bundle_missing"),
    ]
    for threshold, code in cases:
        assert code_of(store.verify, threshold) == code
        s["assertions"]["min_clearance"] = threshold
        assert failing(run_checks(build_hall(), s, evidence=store, render=False)) == {"min_clearance": "error"}
    evidence(tmp_path / "changed", text=TEXT.replace("1.00", "0.80"))
    assert code_of(EvidenceStore(tmp_path / "changed").verify, good) == "citation.document_changed"
    raw = (tmp_path / "ev/bundles/b.json").read_text()
    (tmp_path / "ev/bundles/b.json").write_text(raw.replace("Example Town", "Another Town"))
    assert code_of(EvidenceStore, tmp_path / "ev") == "evidence.digest"
    del good["citation"]
    s["assertions"]["min_clearance"] = good
    assert code_of(run_checks, build_hall(), s, render=False) == "schema.invalid"


def test_review_card_carries_cited_limits(tmp_path):
    s = scenario()
    s["assertions"]["min_clearance"] = threshold_from(evidence(tmp_path / "ev"), "ev-1", "1.00", "m")
    store = EvidenceStore(tmp_path / "ev")
    c = card(*(run_checks(hall, s, evidence=store, render=False) for hall in (build_hall(3.4), build_hall())))
    (cited,) = c["citations"]
    assert cited["check"] == "min_clearance" and TEXT[cited["char_start"] : cited["char_end"]] == cited["quote"] == QUOTE
    shown = markdown(c)
    assert "| min_clearance | 1.00 m | 0.75 m (fail) | 1.20 m (pass) |" in shown
    assert f"- **min_clearance**, 1.00 m: “{QUOTE}”" in shown and sha256(TEXT) in shown


def test_card_values_are_not_rounded():
    shown = [_show(*v) for v in ((9150, "0.1mm"), (9146, "0.1mm"), (10000, "0.1mm"), (13050, "ms"), (995000, "ppm"), (100, "count"), (0, "0.1mm"), (None, "ms"))]
    assert shown == ["0.915 m", "0.9146 m", "1.00 m", "13.05 s", "99.5 %", "100", "0.00 m", "none"]


def test_picture_labels_never_make_a_failure_look_like_a_pass():
    door = {"floor": "L0", "at": [0, 0], "width": 9149}
    report = {"topology": {"ok": {"corridors": [], "doors": [door], "egress": [], "stranded": []}}}
    marks, _ = verify._callouts(report, [{"name": "min_clearance", "limit": 9150}], "L0")
    assert [m["label"] for m in marks] == ["0.91 m < 0.915 m"]


def test_review_card(tmp_path, render):
    if not render:
        pytest.skip("no EGL")
    a, b = run_checks(build_hall(3.4), scenario()), run_checks(build_hall(), scenario())
    card = write_card(a, b, tmp_path / "card")
    assert card["baseline"]["approved"] is False and card["proposal"]["approved"] is True
    text = (tmp_path / "card/card.md").read_text()
    assert "0.75 m (fail)" in text and "1.20 m (pass)" in text
    for side in ("baseline", "proposal"):
        for path in card[side]["renders"].values():
            assert sha256((tmp_path / "card" / path).read_bytes()) in path
    assert loads((tmp_path / "card/card.json").read_bytes()) == card
