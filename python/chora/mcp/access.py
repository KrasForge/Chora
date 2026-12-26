"""Who may call. The token file has the form of the other servers in the suite, with tokens of 32
characters or more:

    {"<token>": {"client_id": "techne", "scopes": ["chora:use"]}}

    chora:read       read-only MCP graph retrieval tools (personalized_pagerank)
    chora:use        all MCP tools
    chora:validate   POST /v1/validate, for the Praxis host
"""

import hashlib
import hmac
import json
import stat
import sys
from pathlib import Path
from typing import Any

from chora.errors import ChoraError

READ, USE, VALIDATE = "chora:read", "chora:use", "chora:validate"
SHORTEST_TOKEN = 32
OPEN = {"/healthz"}
READ_TOOLS = frozenset(
    {
        "personalized_pagerank",
        "chora_mev_route_closure",
        "inspect_witness_trajectory",
        "project_csr_viewport",
    }
)
_READ_METHODS = frozenset({"initialize", "notifications/initialized", "tools/list", "ping"})
_MAX_INSPECT_BODY = 1 << 20


def _digest(token: str) -> bytes:
    return hashlib.sha256(token.encode("utf-8", "surrogateescape")).digest()


def load_tokens(path: Path) -> list[tuple[bytes, frozenset[str]]]:
    def bad(why: str) -> ChoraError:
        return ChoraError("tokens.invalid", f"token file: {why}")

    try:
        info = path.stat()
        if not stat.S_ISREG(info.st_mode) or info.st_mode & 0o027:
            raise bad("only the owner may write it, only owner and group may read it")
        doc = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        if isinstance(exc, ChoraError):
            raise
        raise bad("not readable, or not JSON") from None  # the parser's message could quote a token
    if not isinstance(doc, dict) or not doc:
        raise bad("it names no caller")
    found = []
    for token, who in doc.items():
        if len(token) < SHORTEST_TOKEN or not token.isascii() or token != token.strip():
            raise bad(f"a token has {SHORTEST_TOKEN} characters or more, all ASCII")
        if not isinstance(who, dict) or set(who) != {"client_id", "scopes"} or not isinstance(who["scopes"], list):
            raise bad("a caller has client_id and scopes")
        scopes = frozenset(s for s in who["scopes"] if isinstance(s, str) and s.startswith("chora:"))
        if scopes - {READ, USE, VALIDATE}:
            raise bad("there is no such scope")
        found.append((_digest(token), scopes))
    return found


def _is_read_only_mcp_request(body: bytes) -> bool:
    try:
        payload = json.loads(body)
    except ValueError:
        return False
    items = payload if isinstance(payload, list) and payload else [payload] if isinstance(payload, dict) else []
    if not items:
        return False
    for item in items:
        if not isinstance(item, dict):
            return False
        method = item.get("method")
        if method in _READ_METHODS:
            continue
        if method == "tools/call":
            params = item.get("params")
            if isinstance(params, dict) and params.get("name") in READ_TOOLS:
                continue
        return False
    return True


class Guard:
    """Lets a request through only with a token that has the scope of its path. The file is read again
    for every request, so a rotated token counts at once and a broken file lets nobody in."""

    def __init__(self, app: Any, tokens: Path):
        load_tokens(tokens)
        self.app, self.tokens = app, tokens

    def _authenticate(self, scope: Any) -> tuple[int, frozenset[str]]:
        if scope["path"] in OPEN:
            return 200, frozenset()
        given = [value for name, value in scope["headers"] if name == b"authorization"]
        kind, _, token = (given[0] if len(given) == 1 else b"").decode("latin-1").partition(" ")
        if kind.lower() != "bearer":
            return 401, frozenset()
        try:
            callers = load_tokens(self.tokens)
        except ChoraError as exc:
            print(f"nobody gets in: {exc.detail}", file=sys.stderr)
            return 401, frozenset()
        scopes: frozenset[str] | None = None
        mine = _digest(token.strip())
        for known, granted in callers:  # all of them, so the time says nothing
            if hmac.compare_digest(known, mine):
                scopes = granted
        if scopes is None:
            return 401, frozenset()
        path = scope["path"]
        if path == "/v1/validate":
            return (200 if VALIDATE in scopes else 403), scopes
        if path == "/mcp":
            return (200 if (USE in scopes or READ in scopes) else 403), scopes
        return 403, scopes

    def _status(self, scope: Any) -> int:
        return self._authenticate(scope)[0]

    async def __call__(self, scope: Any, receive: Any, send: Any) -> None:
        from starlette.responses import Response

        if scope["type"] == "http":
            status, scopes = self._authenticate(scope)
            if status != 200:
                headers = {"WWW-Authenticate": "Bearer"} if status == 401 else None
                await Response(status_code=status, headers=headers)(scope, receive, send)
                return
            if scope["path"] == "/mcp" and USE not in scopes and READ in scopes and scope.get("method") == "POST":
                body = bytearray()
                while True:
                    message = await receive()
                    if message["type"] != "http.request":
                        break
                    body += message.get("body", b"")
                    if len(body) > _MAX_INSPECT_BODY:
                        await Response(status_code=413)(scope, receive, send)
                        return
                    if not message.get("more_body", False):
                        break
                if not _is_read_only_mcp_request(bytes(body)):
                    await Response(status_code=403)(scope, receive, send)
                    return
                delivered = False

                async def replay() -> Any:
                    nonlocal delivered
                    if not delivered:
                        delivered = True
                        return {"type": "http.request", "body": bytes(body), "more_body": False}
                    return await receive()

                await self.app(scope, replay, send)
                return
            await self.app(scope, receive, send)
        elif scope["type"] == "lifespan":
            await self.app(scope, receive, send)
