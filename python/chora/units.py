"""Exact unit conversion. Values are decimal text, so nothing is rounded before the comparison."""

import re
from fractions import Fraction

from chora.errors import ChoraError

GRID = 10000  # scene units per metre
_LENGTH = {"m": Fraction(1), "cm": Fraction(1, 100), "mm": Fraction(1, 1000), "in": Fraction(254, 10000), "ft": Fraction(3048, 10000)}
_TIME = {"s": Fraction(1), "min": Fraction(60)}
_RATIO = {"ratio": Fraction(1), "percent": Fraction(1, 100)}
_NUMBER = r"\d{1,9}(?:\.\d{1,9})?"


def number(text: str) -> Fraction:
    if not re.fullmatch(_NUMBER, text):
        raise ChoraError("threshold.value", f"'{text}' is not a plain decimal number")
    return Fraction(text)


def _si(value: str, unit: str, table: dict[str, Fraction], kind: str) -> Fraction:
    if unit not in table:
        raise ChoraError("threshold.unit", f"'{unit}' is not a unit of {kind}")
    return number(value) * table[unit]


def _up(f: Fraction) -> int:
    return -(-f.numerator // f.denominator)


def length(value: str, unit: str) -> int:
    """Minimum width in 0.1 mm, rounded up: rounding never loosens a limit."""
    return _up(_si(value, unit, _LENGTH, "length") * GRID)


def milliseconds(value: str, unit: str) -> int:
    f = _si(value, unit, _TIME, "time") * 1000
    return f.numerator // f.denominator


def ppm(value: str, unit: str) -> int:
    f = _si(value, unit, _RATIO, "proportion") * 1_000_000
    if f > 1_000_000:
        raise ChoraError("threshold.value", "a proportion cannot exceed 100 percent")
    return _up(f)
