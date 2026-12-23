#include "bindings.h"

#include "chora/graph/csr.h"
#include "chora/io/viewport.h"

#include <cstring>

namespace nb = nanobind;
using namespace chora;

namespace {

constexpr const char* kStream = "arrow_array_stream";

nb::object arrayOf(const arrow::Output& c) {
    const auto view = [&](auto zero) {
        using T = decltype(zero);
        auto* keep = new std::shared_ptr<const void>(c.owner);
        nb::capsule owner(keep, [](void* p) noexcept { delete static_cast<std::shared_ptr<const void>*>(p); });
        const std::size_t shape[1] = {static_cast<std::size_t>(c.length)};
        return nb::cast(nb::ndarray<nb::numpy, const T, nb::ndim<1>>(static_cast<const T*>(c.data), 1, shape, owner));
    };
    switch (c.type) {
    case arrow::Type::Float64: return view(double{});
    case arrow::Type::Float32: return view(float{});
    case arrow::Type::Int64: return view(std::int64_t{});
    case arrow::Type::Int32: return view(std::int32_t{});
    case arrow::Type::UInt64: return view(std::uint64_t{});
    case arrow::Type::UInt32: return view(std::uint32_t{});
    case arrow::Type::UInt8: return view(std::uint8_t{});
    default: throw Error("arrow.type", "text columns are not exported");
    }
}

Columns columnsOf(const std::shared_ptr<const graph::Csr>& g) {
    // Aliasing pointers: each column keeps the whole graph alive and points at one of its vectors.
    const auto part = [&](const char* name, const auto& v) {
        using V = std::decay_t<decltype(v)>;
        return arrow::output(name, std::shared_ptr<const V>(g, &v));
    };
    return {{part("target", g->targets), part("row", g->rows), part("weight", g->weights)}};
}

std::uintptr_t addressOf(const arrow::Table& t, const std::string& name) {
    const arrow::Column& c = t.at(name);
    return c.chunks.empty() ? 0 : reinterpret_cast<std::uintptr_t>(c.chunks[0].data);
}

using AnyArray = nb::ndarray<nb::c_contig, nb::device::cpu>;

} // namespace

arrow::Table tableOf(nb::handle object) {
    if (!nb::hasattr(object, "__arrow_c_stream__")) throw Error("arrow.invalid", "the object has no __arrow_c_stream__");
    nb::object capsule = object.attr("__arrow_c_stream__")();
    auto* stream = static_cast<ArrowArrayStream*>(PyCapsule_GetPointer(capsule.ptr(), kStream));
    if (!stream) throw nb::python_error();
    return arrow::importStream(stream);
}

void bindTables(nb::module_& m) {
    nb::class_<Columns>(m, "Columns")
        .def("__arrow_c_stream__", [](const Columns& c, nb::handle) {
            auto* stream = new ArrowArrayStream;
            arrow::exportStream(c.list, stream);
            PyObject* capsule = PyCapsule_New(stream, kStream, [](PyObject* o) {
                auto* s = static_cast<ArrowArrayStream*>(PyCapsule_GetPointer(o, kStream));
                if (s->release) s->release(s);
                delete s;
            });
            return nb::steal(capsule);
        }, nb::arg("requested_schema") = nb::none())
        .def("names", [](const Columns& c) {
            std::vector<std::string> out;
            for (const auto& x : c.list) out.push_back(x.name);
            return out;
        })
        .def("__getitem__", [](const Columns& c, const std::string& name) {
            for (const auto& x : c.list)
                if (x.name == name) return arrayOf(x);
            throw Error("arrow.column", "there is no column '" + name + "'");
        })
        .def("__len__", [](const Columns& c) { return c.list.empty() ? 0 : c.list[0].length; });

    struct Graph {
        std::shared_ptr<const graph::Csr> csr;
    };
    nb::class_<Graph>(m, "Graph")
        .def("__init__", [](Graph* self, nb::handle edges, const std::string& s, const std::string& t, const std::string& w) {
            const arrow::Table table = tableOf(edges);
            nb::gil_scoped_release free;
            new (self) Graph{std::make_shared<const graph::Csr>(graph::buildCsr(table, s, t, w))};
        }, nb::arg("edges"), nb::arg("source") = "source", nb::arg("target") = "target", nb::arg("weight") = "")
        .def_prop_ro("node_count", [](const Graph& g) { return g.csr->nodes(); })
        .def_prop_ro("edge_count", [](const Graph& g) { return g.csr->edges(); })
        .def("offsets", [](const Graph& g) { return arrayOf(arrow::output("offset", std::shared_ptr<const std::vector<std::uint32_t>>(g.csr, &g.csr->offsets))); })
        .def("edges", [](const Graph& g) { return columnsOf(g.csr); })
        .def("node_ids", [](const Graph& g) -> nb::object {
            if (!g.csr->names.empty()) return nb::cast(g.csr->names);
            return arrayOf(arrow::output("id", std::shared_ptr<const std::vector<std::int64_t>>(g.csr, &g.csr->ids)));
        });

    m.def("column_address", [](nb::handle table, const std::string& name) { return addressOf(tableOf(table), name); }, "Where the engine sees the first value of a column. For the test that nothing is copied.");
    m.def("write_viewport", [](const std::string& kind, std::uint64_t tick, const std::string& digest, const std::vector<std::pair<std::string, AnyArray>>& sections) {
        viewport::Frame f{kind, tick, digest, {}};
        for (const auto& [name, a] : sections) {
            viewport::Section s;
            s.name = name;
            if (a.dtype() == nb::dtype<float>()) s.type = viewport::Type::F32;
            else if (a.dtype() == nb::dtype<std::uint32_t>()) s.type = viewport::Type::U32;
            else if (a.dtype() == nb::dtype<std::uint8_t>()) s.type = viewport::Type::U8;
            else throw Error("viewport.section", "'" + name + "' must be float32, uint32 or uint8");
            if (a.ndim() < 1 || a.ndim() > 2) throw Error("viewport.section", "'" + name + "' must have one or two dimensions");
            s.count = a.shape(0);
            s.components = a.ndim() == 2 ? static_cast<std::uint32_t>(a.shape(1)) : 1;
            s.data = a.data();
            f.sections.push_back(s);
        }
        const std::string out = viewport::write(f);
        return nb::bytes(out.data(), out.size());
    }, nb::arg("kind"), nb::arg("tick"), nb::arg("digest"), nb::arg("sections"));
    m.def("check_viewport", [](nb::bytes data) {
        const std::string copy(data.c_str(), data.size()); // aligned
        const viewport::Frame f = viewport::read(copy.data(), copy.size());
        std::vector<std::pair<std::string, std::uint64_t>> out;
        for (const auto& s : f.sections) out.emplace_back(s.name, s.count);
        return out;
    });
}
