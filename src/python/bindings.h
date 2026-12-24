#pragma once

#include <nanobind/nanobind.h> // first, because Python.h sets feature macros

#include "chora/core/error.h"
#include "chora/core/version.h"
#include "chora/graph/csr.h"
#include "chora/io/arrow.h"

#include <nanobind/ndarray.h>
#include <nanobind/stl/map.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

// Columns that Python may read in place: through __arrow_c_stream__ (pyarrow, DuckDB) or as NumPy arrays.
// Each reader holds the buffer itself, so it stays valid after this object is gone.
struct Columns {
    std::vector<chora::arrow::Output> list;
};

// Any object with __arrow_c_stream__. Its buffers are used where they are.
chora::arrow::Table tableOf(nanobind::handle object);

using ClampTuple = std::tuple<std::string, std::uint64_t, std::uint64_t>; // name, first tick, last tick

nanobind::object arrayOf(const chora::arrow::Output& column); // a NumPy array on the engine's buffer
Columns columnsOf(const std::shared_ptr<const chora::graph::Csr>& graph);

void bindGraphs(nanobind::module_& m);
void bindTables(nanobind::module_& m);
void bindDynamics(nanobind::module_& m);
