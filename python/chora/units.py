"""Exact unit conversion. Values are decimal text, so nothing is rounded before the comparison."""

import re
from fractions import Fraction

from chora.errors import ChoraError

GRID = 10000  # scene units per metre
_LENGTH = {"m": Fraction(1), "cm": Fraction(1, 100), "mm": Fraction(1, 1000), "in": Fraction(254, 10000), "ft": Fraction(3048, 10000)}
_TIME = {"s": Fraction(1), "min": Fraction(60)}
_RATIO = {"ratio": Fraction(1), "percent": Fraction(1, 100)}
_ALIASES = {
    "metre": "m", "metres": "m", "meter": "m", "meters": "m", "millimetre": "mm", "millimetres": "mm", "millimeters": "mm",
    "centimetre": "cm", "centimetres": "cm", "centimeters": "cm", "inch": "in", "inches": "in", '"': "in", "foot": "ft", "feet": "ft",
    "second": "s", "seconds": "s", "sec": "s", "minute": "min", "minutes": "min", "%": "percent", "per cent": "percent",
}  # fmt: skip
_NUMBER = r"\d{1,9}(?:\.\d{1,9})?"
_WORDS = "|".join(sorted((re.escape(u) for u in {*_LENGTH, *_TIME, *_RATIO, *_ALIASES}), key=len, reverse=True))
_QUANTITY = re.compile(rf"(?<![\w.,])({_NUMBER}|\d{{1,9}},\d{{1,9}})\s*({_WORDS})(?![\w])", re.IGNORECASE)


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


def metres(grid: int) -> str:
    """Exact, with at least two decimals: a rounded limit would differ from the one that is cited."""
    whole, part = divmod(grid, GRID)
    return f"{whole}.{f'{part:04d}'.rstrip('0').ljust(2, '0')} m"


def milliseconds(value: str, unit: str) -> int:
    f = _si(value, unit, _TIME, "time") * 1000
    return f.numerator // f.denominator


def ppm(value: str, unit: str) -> int:
    f = _si(value, unit, _RATIO, "proportion") * 1_000_000
    if f > 1_000_000:
        raise ChoraError("threshold.value", "a proportion cannot exceed 100 percent")
    return _up(f)


def mentions(text: str, value: str, unit: str) -> bool:
    """Whether the text states this value in this unit, e.g. ``0,90 m`` for ("0.9", "m")."""
    want = number(value)
    return any(
        Fraction(n.replace(",", ".")) == want and _ALIASES.get(u.lower(), u.lower()) == unit for n, u in _QUANTITY.findall(text)
    )
