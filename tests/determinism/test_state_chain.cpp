// World states encode the same way whatever the storage order, and every retained tick comes back bit
// for bit (CHORA-INV-02).
#include "Check.h"
#include "core/sim/Simulation.h"
#include "ecs_rewind/TickLog.h"

using namespace chora;
using namespace IKore::ecs;

struct Pos {
    double x = 0;
    std::vector<int> trail;
    template <typename V> void fields(V& v) { v(x); v(trail); }
};
struct Tag {
    bool on = false;
    float f = 0;
    template <typename V> void fields(V& v) { v(on); v(f); }
};

static void checkCodec() {
    WorldCodec codec, reversed;
    codec.component<Pos>("pos").component<Tag>("tag");
    reversed.component<Tag>("tag").component<Pos>("pos");
    Registry a;
    std::vector<Entity> es;
    for (int i = 0; i < 50; ++i) es.push_back(a.create());
    for (int i = 0; i < 50; i += 2) a.add<Pos>(es[i], {i * 0.1, {i, -i}});
    for (int i = 0; i < 50; i += 3) a.add<Tag>(es[i], {true, -0.0f});
    for (int i = 0; i < 50; i += 7) a.destroy(es[i]);
    a.remove<Pos>(es[2]);
    Bytes one, two, three;
    codec.encode(a, one);
    reversed.encode(a, two);
    CHECK(one == two); // registration order does not show

    Registry b;
    b.add<Tag>(b.create(), {});
    Reader r(one.data(), one.size());
    codec.decode(r, b);
    codec.encode(b, three);
    CHECK(one == three);
    CHECK(!b.isValid(es[0]) && b.isValid(es[1]) && b.get<Pos>(es[4]).trail == (std::vector<int>{4, -4}));
    const Entity na = a.create(), nb = b.create(); // future handles match too
    CHECK(na == nb);
    CHECK(canonicalOrder<Pos>(a).size() == canonicalOrder<Pos>(b).size());

    Bytes cut(one.begin(), one.begin() + static_cast<std::ptrdiff_t>(one.size() / 2));
    CHECK(rejection([&] { Registry c; Reader rr(cut.data(), cut.size()); codec.decode(rr, c); }) == "rewind.corrupt");
}

static void checkLog() {
    IKore::sim::DeterministicRng rng(3);
    TickLog log(100, 8);
    std::vector<Bytes> truth;
    Bytes s(300, 0);
    for (std::uint64_t t = 0; t < 400; ++t) {
        for (int k = 0; k < 12; ++k) s[static_cast<std::size_t>(rng.nextInt(0, static_cast<int>(s.size()) - 1))] = static_cast<std::uint8_t>(rng.nextU64());
        if (t % 9 == 0) s.resize(static_cast<std::size_t>(rng.nextInt(1, 400)), 7);
        truth.push_back(s);
        log.push(t, s);
    }
    CHECK(log.newest() == 399 && log.oldest() <= 300 && log.oldest() > 280);
    for (std::uint64_t t = log.oldest(); t <= 399; ++t) CHECK(log.at(t) == truth[t]);
    CHECK(!log.holds(log.oldest() - 1));
    CHECK(log.truncate(350) == truth[350] && log.newest() == 350);
    log.push(351, truth[351]);
    CHECK(log.at(351) == truth[351]);
}

int main() {
    checkCodec();
    checkLog();
    return finish("state chain");
}
