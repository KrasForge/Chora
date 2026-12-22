"""Thin layer over the C++ engine: Python objects in and out, engine errors as ``ChoraError``."""

import json
from collections.abc import Callable
from typing import Any

from chora import _engine
from chora.bundle import SceneBundle
from chora.canonical import dumps
from chora.errors import ChoraError


def call(fn: Callable[..., Any], *args: Any) -> Any:
    try:
        return fn(*args)
    except _engine.EngineError as exc:
        raise ChoraError(*exc.args) from None


def version() -> str:
    return _engine.version()


def check_scene(b: SceneBundle) -> None:
    call(_engine.check_scene, b.scene_json, b.geometry)


def analyze(b: SceneBundle, body_radius: int, required: int) -> dict[str, Any]:
    return json.loads(call(_engine.analyze, b.scene_json, b.geometry, body_radius, required))


def encroachments(b: SceneBundle) -> list[dict[str, Any]]:
    return json.loads(call(_engine.encroachments, b.scene_json, b.geometry))


def sightlines(b: SceneBundle, request: dict[str, Any], threads: int = 4) -> dict[str, Any]:
    return json.loads(call(_engine.sightlines, b.scene_json, b.geometry, dumps(request), threads))


def room_solids(b: SceneBundle) -> list[dict[str, Any]]:
    return json.loads(call(_engine.room_solids, b.scene_json, b.geometry))


def session(b: SceneBundle, scenario: dict[str, Any]) -> Any:
    return call(_engine.Session, b.scene_json, b.geometry, dumps(scenario))


def render(b: SceneBundle, request: dict[str, Any]) -> tuple[bytes, str, str]:
    """PNG bytes, pixel hash and the name of the software renderer."""
    return call(_engine.render, b.scene_json, b.geometry, dumps(request))
