"""Who may call. The token file has the form of the other servers in the suite, with tokens of 32
characters or more:

    {"<token>": {"client_id": "techne", "scopes": ["chora:use"]}}

    chora:use        the MCP tools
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

USE, VALIDATE = "chora:use", "chora:validate"
SHORTEST_TOKEN = 32
OPEN = {"/healthz"}
_NEEDS = {"/mcp": USE, "/v1/validate": VALIDATE}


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
        if scopes - {USE, VALIDATE}:
            raise bad("there is no such scope")
        found.append((_digest(token), scopes))
    return found


class Guard:
    """Lets a request through only with a token that has the scope of its path. The file is read again
    for every request, so a rotated token counts at once and a broken file lets nobody in."""

    def __init__(self, app: Any, tokens: Path):
        load_tokens(tokens)
        self.app, self.tokens = app, tokens

    def _status(self, scope: Any) -> int:
        if scope["path"] in OPEN:
            return 200
        given = [value for name, value in scope["headers"] if name == b"authorization"]
        kind, _, token = (given[0] if len(given) == 1 else b"").decode("latin-1").partition(" ")
        if kind.lower() != "bearer":
            return 401
        try:
            callers = load_tokens(self.tokens)
        except ChoraError as exc:
            print(f"nobody gets in: {exc.detail}", file=sys.stderr)
            return 401
        scopes, mine = None, _digest(token.strip())
        for known, granted in callers:  # all of them, so the time says nothing
            if hmac.compare_digest(known, mine):
                scopes = granted
        if scopes is None:
            return 401
        return 200 if _NEEDS.get(scope["path"]) in scopes else 403

    async def __call__(self, scope: Any, receive: Any, send: Any) -> None:
        from starlette.responses import Response

        if scope["type"] == "http" and (status := self._status(scope)) != 200:
            headers = {"WWW-Authenticate": "Bearer"} if status == 401 else None
            await Response(status_code=status, headers=headers)(scope, receive, send)
        elif scope["type"] in ("http", "lifespan"):
            await self.app(scope, receive, send)
