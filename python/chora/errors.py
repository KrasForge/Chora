from collections.abc import Iterator
from contextlib import contextmanager


class ChoraError(ValueError):
    """A refused input or a check that could not run. ``code`` is stable, ``detail`` is for people."""

    def __init__(self, code: str, detail: str):
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


class ZeroSourceViolation(ChoraError):
    """Raised fail-closed when a payload attempts to pass raw target source code to Chora."""

    def __init__(self, detail: str):
        super().__init__("zero_source.violation", detail)


class PiiViolation(ZeroSourceViolation):
    """Raised fail-closed when a payload attempts to pass raw PII text or forbidden identity fields."""

    def __init__(self, detail: str):
        ChoraError.__init__(self, "zero_pii.violation", detail)


@contextmanager
def engine_errors() -> Iterator[None]:
    """Turns a refusal of the engine into a ``ChoraError`` with the same code."""
    from chora import _engine

    try:
        yield
    except _engine.EngineError as exc:
        raise ChoraError(*exc.args) from None
