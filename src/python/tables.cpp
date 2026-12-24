#include "bindings.h"

#include "chora/graph/csr.h"
#include "chora/io/viewport.h"
#include "chora/sketch/sketch.h"

#include <cstring>

namespace nb = nanobind;
using namespace chora;

namespace {

constexpr const char* kStream = "arrow_array_stream";

} // namespace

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

namespace {

std::uintptr_t addressOf(const arrow::Table& t, const std::string& name) {
    const arrow::Column& c = t.at(name);
    return c.chunks.empty() ? 0 : reinterpret_cast<std::uintptr_t>(c.chunks[0].data);
}

using AnyArray = nb::ndarray<nb::ro, nb::c_contig, nb::device::cpu>;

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
    m.def("read_viewport", [](nb::bytes data) { // name -> array; checked, and copied out of the file
        const std::string copy(data.c_str(), data.size());
        const viewport::Frame f = viewport::read(copy.data(), copy.size());
        nb::dict out;
        for (const auto& s : f.sections) {
            const auto take = [&](auto zero) {
                using T = decltype(zero);
                const std::size_t n = s.count * s.components;
                std::vector<T> v(n);
                if (n) std::memcpy(v.data(), s.data, n * sizeof(T));
                return array(std::move(v), s.components > 1 ? s.components : 0);
            };
            out[s.name.c_str()] = s.type == viewport::Type::F32 ? take(float{}) : s.type == viewport::Type::U32 ? take(std::uint32_t{}) : take(std::uint8_t{});
        }
        return out;
    });
    m.def("read_sketch", &sketch::read, nb::arg("json"), "chora.sketch-v1 to chora.sketch-reading-v1, both as JSON.");
    m.def("check_viewport", [](nb::bytes data) {
        const std::string copy(data.c_str(), data.size()); // aligned
        const viewport::Frame f = viewport::read(copy.data(), copy.size());
        std::vector<std::pair<std::string, std::uint64_t>> out;
        for (const auto& s : f.sections) out.emplace_back(s.name, s.count);
        return out;
    });
}
