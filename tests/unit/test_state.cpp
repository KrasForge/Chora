#include "chora/core/state.h"
#include "check.h"

using namespace chora;

int main() {
    Layout l;
    const int a = l.add("a", 3), b = l.add("b", 20), c = l.add("c", 1);
    CHECK(l[a].offset == 0 && l[b].offset == 8 && l[c].offset == 32 && l.size() == 33);
    CHECK(l.find("b") == b && l.find("nothing") == -1);
    CHECK(rejection([&] { l.add("a", 1); }) == "state.duplicate");
    CHECK(rejection([&] { l.add("d", 0); }) == "state.size");
    CHECK(rejection([&] { l.add("d", std::size_t{1} << 30); }) == "state.size");

    Cells s(l.size());
    CHECK(reinterpret_cast<std::uintptr_t>(s.data()) % kCacheLine == 0);
    const Digest empty = stateSha256(s);
    s[l[b].offset + 5] = 1.0;
    CHECK(stateSha256(s) != empty);
    const Cells fork = s;
    CHECK(stateSha256(fork) == stateSha256(s));
    CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    return finish("state");
}
