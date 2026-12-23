"""Reads Parquet and Arrow files for the engine, and writes Arrow files.

Parquet is compressed, so a file is decoded once, by pyarrow. From then on the engine uses pyarrow's buffers
where they are. An Arrow file on disk is mapped, not read.
"""

from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.ipc
import pyarrow.parquet as pq

from chora.errors import ChoraError

MAX_BYTES = 2 << 30  # of a table in memory
MAX_ROWS = 200_000_000


def read(path: Path, columns: list[str] | None = None) -> pa.Table:
    """A checked table. ``columns`` selects some; the others are not decoded."""
    try:
        with path.open("rb") as f:
            magic = f.read(6)
        if magic[:4] == b"PAR1":
            table = _parquet(path, columns)
        elif magic == b"ARROW1":
            with pa.memory_map(str(path)) as source, pyarrow.ipc.open_file(source) as reader:
                _named(reader.schema, columns)
                table = reader.read_all()
        else:
            raise ChoraError("table.format", f"{path.name} is neither Parquet nor an Arrow file")
        if table.num_rows > MAX_ROWS or table.nbytes > MAX_BYTES:
            raise ChoraError("table.size", f"{path.name} holds more than {MAX_ROWS} rows or {MAX_BYTES >> 30} GiB")
        table.validate(full=True)  # offsets, lengths and null bitmaps, before the engine reads them
        return prepare(table.select(columns) if columns is not None else table)
    except ChoraError:
        raise
    except FileNotFoundError:
        raise ChoraError("file.missing", f"no file {path.name}") from None
    except (pa.ArrowException, OSError, ValueError, UnicodeError) as exc:
        raise ChoraError("table.invalid", f"{path.name}: {str(exc)[:200]}") from None


def _named(schema: Any, columns: list[str] | None) -> None:
    names = schema.names
    if len(set(names)) != len(names):
        raise ChoraError("table.columns", "two columns have the same name")
    missing = [c for c in columns or [] if c not in names]
    if missing:
        raise ChoraError("table.columns", f"no column '{missing[0]}'; there is {', '.join(names)[:200]}")


def _parquet(path: Path, columns: list[str] | None) -> pa.Table:
    """Reads one row group after the other and stops at the limit. What the file says about its own sizes is
    not trusted. (pyarrow's metadata of single columns is avoided: on some damaged files it ends the process.)"""
    with pq.ParquetFile(path) as file:
        _named(file.schema_arrow, columns)
        if file.metadata.num_rows > MAX_ROWS:
            raise ChoraError("table.size", f"{path.name} holds more than {MAX_ROWS} rows")
        parts, size = [file.schema_arrow.empty_table()], 0
        if columns is not None:
            parts = [parts[0].select(columns)]
        for i in range(file.num_row_groups):
            parts.append(file.read_row_group(i, columns=columns).select(parts[0].column_names))
            size += parts[-1].nbytes
            if size > MAX_BYTES:
                raise ChoraError("table.size", f"{path.name} holds more than {MAX_BYTES >> 30} GiB")
        return pa.concat_tables(parts)


def prepare(table: pa.Table) -> pa.Table:
    """Casts what the engine does not take as it is: dictionaries, times, short and boolean numbers."""
    for i, field in enumerate(table.schema):
        t, to = field.type, None
        if pa.types.is_dictionary(t):
            t = to = t.value_type
        if pa.types.is_string_view(t):
            to = pa.string()
        elif pa.types.is_timestamp(t) or pa.types.is_date64(t) or pa.types.is_duration(t):
            to = pa.int64()
        elif pa.types.is_date32(t) or pa.types.is_time32(t) or pa.types.is_int8(t) or pa.types.is_int16(t) or pa.types.is_uint16(t):
            to = pa.int32()
        elif pa.types.is_boolean(t):
            to = pa.uint8()
        elif pa.types.is_float16(t) or pa.types.is_decimal(t):
            to = pa.float64()
        if to is not None:
            table = table.set_column(i, field.name, table.column(i).cast(to))
    return table


def write(path: Path, columns: Any) -> None:
    """Writes anything with ``__arrow_c_stream__`` as an Arrow file."""
    table = pa.table(columns)
    with pa.OSFile(str(path), "wb") as sink, pyarrow.ipc.new_file(sink, table.schema) as writer:
        writer.write_table(table)
