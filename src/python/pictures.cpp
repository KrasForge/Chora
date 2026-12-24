#include "bindings.h"

#include "render_gl/draw.h"

#include <nanobind/stl/optional.h>

namespace nb = nanobind;
using namespace chora;

namespace {

template <typename T>
using List = nb::ndarray<nb::ro, const T, nb::c_contig, nb::device::cpu>;
template <typename T>
std::vector<T> copied(const List<T>& a) { return {a.data(), a.data() + a.size()}; }

template <typename F>
nb::tuple picture(F draw) { // PNG, hash of the pixels, renderer
    std::string png, hash, renderer;
    {
        nb::gil_scoped_release free;
        const render::Image image = render::rasterize(draw());
        png = render::encodePng(image.width, image.height, image.rgb);
        hash = render::pixelHash(image);
        renderer = image.renderer;
    }
    return nb::make_tuple(nb::bytes(png.data(), png.size()), hash, renderer);
}

} // namespace

void bindPictures(nb::module_& m) {
    using PanelTuple = std::tuple<std::string, std::string, List<double>, List<double>, bool, std::vector<double>, std::int64_t>;
    m.def("draw_chart", [](int width, int height, const std::string& title, const std::vector<PanelTuple>& panels) {
        std::vector<render::Panel> list;
        for (const auto& [x, y, xs, ys, line, marks, at] : panels) list.push_back({x, y, copied(xs), copied(ys), line, marks, at});
        return picture([&] { return render::drawChart(width, height, title, list); });
    }, nb::arg("width"), nb::arg("height"), nb::arg("title"), nb::arg("panels"), "Panels: (x name, y name, x values, y values, line or points, vertical marks, point to show or -1).");
    m.def("draw_slice", [](int width, int height, const std::string& title, const List<double>& values, std::pair<double, double> cell, std::pair<double, double> range, bool centred, const std::string& x, const std::string& y, const std::string& unit) {
        if (values.ndim() != 2) throw Error("render.data", "a slice has two dimensions");
        render::Slice s;
        s.ny = static_cast<std::uint32_t>(values.shape(0));
        s.nx = static_cast<std::uint32_t>(values.shape(1));
        std::tie(s.dx, s.dy) = cell;
        std::tie(s.low, s.high) = range;
        s.values = copied(values);
        s.centred = centred;
        s.x = x;
        s.y = y;
        s.unit = unit;
        return picture([&] { return render::drawSlice(width, height, title, s); });
    }, nb::arg("width"), nb::arg("height"), nb::arg("title"), nb::arg("values"), nb::arg("cell"), nb::arg("range"), nb::arg("centred"), nb::arg("x"), nb::arg("y"), nb::arg("unit"));
    m.def("draw_graph", [](int width, int height, const std::string& title, const List<float>& position, const List<std::uint32_t>& edges, const std::optional<List<float>>& size, const std::optional<List<std::uint32_t>>& cluster, std::int64_t focus) {
        render::GraphView g;
        g.nodes = position.size() / 2;
        if (position.size() != 2 * g.nodes || edges.size() % 2 || (size && size->size() != g.nodes) || (cluster && cluster->size() != g.nodes) || (focus >= 0 && !cluster)) throw Error("render.data", "the arrays of the graph do not fit together");
        g.position = position.data();
        g.edge = edges.data();
        g.edges = edges.size() / 2;
        g.size = size ? size->data() : nullptr;
        g.cluster = cluster ? cluster->data() : nullptr;
        g.focus = focus;
        return picture([&] { return render::drawGraph(width, height, title, g); });
    }, nb::arg("width"), nb::arg("height"), nb::arg("title"), nb::arg("position"), nb::arg("edges"), nb::arg("size") = nb::none(), nb::arg("cluster") = nb::none(), nb::arg("focus") = -1);
}
