#include "api/Api.h"

#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/map.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

namespace nb = nanobind;
using namespace chora;

namespace {

using Bytes1 = nb::ndarray<const std::uint8_t, nb::ndim<1>, nb::c_contig, nb::device::cpu>;
using Offsets = nb::ndarray<const std::int64_t, nb::ndim<1>, nb::c_contig, nb::device::cpu>;
using Triple = std::tuple<double, double, double>;
using Anchor = std::tuple<double, double, double, double, double>; // x0, y0, x1, y1, metres

crs::ScaleAnchor anchorOf(const Anchor& a) { return {{std::get<0>(a), std::get<1>(a)}, {std::get<2>(a), std::get<3>(a)}, std::get<4>(a)}; }
api::Origin originOf(const Triple& t) { return {std::get<0>(t), std::get<1>(t), std::get<2>(t)}; }
crs::Vec3d vec(const Triple& t) { return {std::get<0>(t), std::get<1>(t), std::get<2>(t)}; }
std::size_t rowsOf(const Offsets& o) {
    if (o.shape(0) < 1) throw Error("wkb.invalid", "layer has no row offsets");
    return o.shape(0) - 1;
}

PyObject* engineError = nullptr;

} // namespace

NB_MODULE(_engine, m) {
    m.doc() = "Chora verification engine";
    engineError = PyErr_NewException("chora._engine.EngineError", PyExc_ValueError, nullptr);
    m.attr("EngineError") = nb::handle(engineError);
    nb::register_exception_translator([](const std::exception_ptr& p, void*) {
        try {
            std::rethrow_exception(p);
        } catch (const Error& e) { // args: (code, detail)
            const nb::tuple args = nb::make_tuple(e.code(), e.detail());
            PyErr_SetObject(engineError, args.ptr());
        }
    });
    const auto release = nb::call_guard<nb::gil_scoped_release>();

    m.def("version", &api::engineVersion);
    m.def("check_scene", [](const std::string& s, const api::Geometry& g) { api::loadScene(s, g); }, release);
    m.def("analyze", [](const std::string& s, const api::Geometry& g, std::int64_t body, std::int64_t need) { return api::analyze(api::loadScene(s, g), body, need); }, release);
    m.def("encroachments", [](const std::string& s, const api::Geometry& g) { return api::encroachmentReport(api::loadScene(s, g)); }, release);
    m.def("sightlines", [](const std::string& s, const api::Geometry& g, const std::string& rq, int threads) { return api::sightlines(api::loadScene(s, g), rq, threads); }, release);
    m.def("room_solids", [](const std::string& s, const api::Geometry& g) { return api::roomSolids(api::loadScene(s, g)); }, release);
    m.def("render", [](const std::string& s, const api::Geometry& g, const std::string& rq) {
        api::Picture p;
        {
            nb::gil_scoped_release free;
            p = api::renderScene(api::loadScene(s, g), rq);
        }
        return nb::make_tuple(nb::bytes(p.png.data(), p.png.size()), p.pixelHash, p.renderer);
    });

    nb::class_<api::Session>(m, "Session")
        .def(nb::init<const std::string&, const api::Geometry&, const std::string&, std::uint64_t>(), nb::arg("scene"), nb::arg("geometry"),
             nb::arg("scenario"), nb::arg("history") = std::uint64_t{1} << 20, release)
        .def("run", &api::Session::run, release)
        .def("rewind", &api::Session::rewind, release)
        .def("chain", &api::Session::chain)
        .def("report", &api::Session::report)
        .def("snapshot", &api::Session::snapshot)
        .def("heat", &api::Session::heat)
        .def_prop_ro("finished", &api::Session::finished)
        .def_prop_ro("tick", &api::Session::tick)
        .def_prop_ro("oldest_tick", &api::Session::oldestTick)
        .def_prop_ro("state_sha256", &api::Session::stateHash)
        .def_prop_ro("chain_sha256", &api::Session::chainHash);

    // Importers. Arrays are read in place, without copying the column buffers.
    m.def("gltf_mesh", [](Bytes1 d, Triple at, double yaw) { return importers::meshJson(importers::placeMesh(importers::readGltf(d.data(), d.shape(0)), vec(at), yaw)); }, release);
    m.def("place_mesh", [](nb::ndarray<const double, nb::shape<-1, 3>, nb::c_contig, nb::device::cpu> v, nb::ndarray<const std::uint32_t, nb::shape<-1, 3>, nb::c_contig, nb::device::cpu> t, Triple at, double yaw) {
        return importers::meshJson(importers::placeMesh(importers::meshFromArrays(v.data(), v.shape(0), t.data(), t.shape(0)), vec(at), yaw));
    }, release);
    m.def("step_info", &api::stepInfo, release);
    m.def("svg_plan", [](const std::string& svg, Anchor a, double x, double y) { return api::planJson(importers::readSvgPlan(svg, anchorOf(a), {x, y})); }, release);
    m.def("sketch_plan", [](Bytes1 px, int w, int h, int channels, double grid, Anchor a, double x, double y) {
        if (w < 1 || h < 1 || (channels != 1 && channels != 3) || px.shape(0) != static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * static_cast<std::size_t>(channels))
            throw Error("sketch.size", "pixel buffer does not match the picture size");
        importers::SketchOptions opt;
        opt.channels = channels;
        opt.gridPixels = grid;
        return api::planJson(importers::readSketchPlan(px.data(), w, h, opt, anchorOf(a), {x, y}));
    }, release);
    m.def("project_polygons", [](Bytes1 d, Offsets o, const std::string& crs, Triple origin) { return api::projectPolygons(d.data(), d.shape(0), o.data(), rowsOf(o), crs, originOf(origin)); }, release);
    m.def("project_terrain", [](Bytes1 d, Offsets o, const std::string& crs, Triple origin) { return api::projectTerrain(d.data(), d.shape(0), o.data(), rowsOf(o), crs, originOf(origin)); }, release);
}
