// CHORA-INV-02: a 10,000-tick crowd run, rewound and replayed, reproduces every state hash; and the
// final hash equals a constant, so different compilers and machines are compared with each other.
#include "Check.h"
#include "Scenes.h"
#include "sim/Evacuation.h"

#include <cstdlib>
#include <cstring>

// Sanitizers make this some fifty times slower, so there it runs a tenth of the length unless
// CHORA_FULL_TICKS is set. The full length and the constant are checked by every normal build.
#if defined(__SANITIZE_ADDRESS__)
#define CHORA_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CHORA_SANITIZED 1
#endif
#endif
#ifndef CHORA_SANITIZED
#define CHORA_SANITIZED 0
#endif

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

    const std::uint64_t part = CHORA_SANITIZED && !std::getenv("CHORA_FULL_TICKS") ? 10 : 1, ticks = 10000 / part;
    const Scene scene = parseScene(scenes::tower());
    const std::string scenario = scenes::crowd(60, R"({"tick":)" + std::to_string(4000 / part) + R"(,"kind":"block_stair","target":"st-primary"})", 2026, "", 20000, true);
    EvacuationSim sim(scene, parseScenario(scenario, scene));
    CHECK(sim.run(ticks) == ticks);
    const auto forward = sim.chain(0, ticks);
    CHECK(forward.size() == ticks + 1);
    const std::string state = sim.stateHash();
    int moving = 0;
    for (const auto& a : sim.agents()) moving += a.status == AgentStatus::Walking || a.status == AgentStatus::OnStair;
    CHECK(moving == 60); // the crowd is still busy at the end, so the hashes mean something

    for (std::uint64_t target : {ticks - 1, 4000 / part + 1, 4000 / part, 4000 / part - 1, 1234 / part, std::uint64_t{0}}) { // both sides of the perturbation
        CHECK(sim.rewind(target));
        CHECK(sim.tick() == target && sim.chainHash() == forward[target]);
        sim.run(ticks - target);
        CHECK(sim.chain(0, ticks) == forward);
        CHECK(sim.stateHash() == state);
    }
    CHECK(!sim.rewind(ticks + 1));
    EvacuationSim fresh(scene, parseScenario(scenario, scene), 500); // short history, same states
    fresh.run(ticks);
    CHECK(fresh.stateHash() == state);
    CHECK(!fresh.rewind(100 / part));
    CHECK(fresh.rewind(ticks - 400));

    std::printf("chain at tick %d: %s\n", static_cast<int>(ticks), forward.back().c_str());
    if (part == 1) CHECK(forward.back() == "a286eb9bbe19deb0201a634ec39c90deaa955672f3b2d4dd0663a36e295164e1");
    return finish("state chain");
}
