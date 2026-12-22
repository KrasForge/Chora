"""A scene bundle: ``scene.json`` plus the meshes it names, each stored under its own SHA-256."""

import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from chora import schema
from chora.canonical import dumps, loads, sha256
from chora.errors import ChoraError

MAX_FILE = 64 * 1024 * 1024
MAX_MESHES = 5000
_DIGEST = re.compile(r"[0-9a-f]{64}")


def read_file(path: Path, limit: int = MAX_FILE) -> bytes:
    try:
        with path.open("rb") as f:
            data = f.read(limit + 1)
    except OSError as exc:
        raise ChoraError("file.unreadable", f"{path.name}: {exc.strerror}") from None
    if len(data) > limit:
        raise ChoraError("limit.file_size", f"{path.name} is larger than {limit} bytes")
    return data


def mesh_ids(scene: dict[str, Any]) -> set[str]:
    named = [o["mesh"] for o in scene.get("obstacles", []) if "mesh" in o]
    return {*named, *(t["mesh"] for t in scene.get("terrain", []))}


@dataclass(frozen=True)
class SceneBundle:
    scene: dict[str, Any]
    geometry: dict[str, str] = field(default_factory=dict)

    def __post_init__(self) -> None:
        schema.check("chora.scene-v1", self.scene)
        if mesh_ids(self.scene) != set(self.geometry):
            raise ChoraError("bundle.incomplete", "the scene and its geometry folder do not name the same meshes")
        for name, body in self.geometry.items():
            if sha256(body) != name:
                raise ChoraError("bundle.digest", f"mesh {name[:16]} does not match its digest")

    @property
    def scene_json(self) -> str:
        return dumps(self.scene)

    @property
    def sha256(self) -> str:
        """Covers the meshes too, because the scene names each one by digest."""
        return sha256(self.scene_json)

    def save(self, folder: Path) -> None:
        (folder / "geometry").mkdir(parents=True, exist_ok=True)
        for name, body in self.geometry.items():
            (folder / "geometry" / f"{name}.json").write_text(body, encoding="utf-8")
        (folder / "scene.json").write_text(self.scene_json, encoding="utf-8")

    @classmethod
    def load(cls, folder: Path) -> "SceneBundle":
        scene = loads(read_file(folder / "scene.json"))
        schema.check("chora.scene-v1", scene)  # before trusting mesh names as file names
        names = sorted(mesh_ids(scene))
        if len(names) > MAX_MESHES:
            raise ChoraError("limit.meshes", f"more than {MAX_MESHES} meshes")
        geometry = {n: read_file(folder / "geometry" / f"{n}.json").decode() for n in names if _DIGEST.fullmatch(n)}
        return cls(scene, geometry)
