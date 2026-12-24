#include "chora/graph/csr.h"
#include "check.h"

#include <cmath>

using namespace chora;

namespace {
template <typename T>
arrow::Output column(const char* name, std::vector<T> v) { return arrow::output(name, std::make_shared<const std::vector<T>>(std::move(v))); }
arrow::Table table(std::vector<arrow::Output> c) {
    ArrowArrayStream s{};
    arrow::exportStream(std::move(c), &s);
    return arrow::importStream(&s);
}
} // namespace

int main() {
    // The buffer goes through untouched and outlives everything but its last reader.
    auto values = std::make_shared<const std::vector<double>>(std::vector<double>{1, 2, 3});
    const double* where = values->data();
    std::weak_ptr<const std::vector<double>> watch = values;
    {
        const arrow::Table t = table({arrow::output("x", std::move(values))});
        values.reset();
        CHECK(t.rows == 3 && t.at("x").chunks[0].data == where && t.at("x").chunks[0].number(2) == 3);
        CHECK(!watch.expired());
        CHECK(rejection([&] { t.at("y"); }) == "arrow.column");
    }
    CHECK(watch.expired());

    using I = std::vector<std::int64_t>;
    const graph::Csr g = graph::buildCsr(table({column("source", I{30, 10, 30, 10}), column("target", I{10, 20, 7, 20}), column("w", std::vector<double>{1, 2, 3, 4})}), "source", "target", "w");
    CHECK(g.ids == (I{7, 10, 20, 30}) && g.offsets == (std::vector<std::uint32_t>{0, 0, 2, 2, 4}));
    CHECK(g.targets == (std::vector<std::uint32_t>{2, 2, 0, 1}) && g.rows == (std::vector<std::uint32_t>{1, 3, 2, 0}) && g.weights == (std::vector<double>{2, 4, 3, 1}));
    // Far-apart IDs take the other way to the same graph.
    const graph::Csr far = graph::buildCsr(table({column("source", I{3000000000000, 10, 3000000000000, 10}), column("target", I{10, 20, -7, 20})}), "source", "target");
    CHECK(far.offsets == g.offsets && far.targets == g.targets && far.ids[0] == -7);
    const graph::Csr both = graph::undirected(g), back = graph::transpose(g);
    CHECK(both.edges() == 8 && back.targets == (std::vector<std::uint32_t>{3, 3, 1, 1}) && back.weights == (std::vector<double>{3, 1, 2, 4}));
    CHECK(graph::buildCsr(table({column("source", I{}), column("target", I{})}), "source", "target").nodes() == 0);

    CHECK(rejection([&] { graph::buildCsr(table({column("source", std::vector<double>{1}), column("target", std::vector<double>{2})}), "source", "target"); }) == "graph.id");
    CHECK(rejection([&] { graph::buildCsr(table({column("source", I{1}), column("target", I{2}), column("w", std::vector<double>{NAN})}), "source", "target", "w"); }) == "graph.weight");
    CHECK(rejection([&] { table({column("a", I{1}), column("b", I{1, 2})}); }) == "arrow.invalid");
    CHECK(rejection([&] { table({column("a", I{1}), column("a", I{1})}); }) == "arrow.duplicate");
    return finish("arrow");
}
