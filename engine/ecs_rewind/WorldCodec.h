#pragma once

#include "common/Error.h"
#include "common/Sha256.h"
#include "core/ecs/Registry.h"
#include "core/ecs/View.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

// Canonical bytes for an ECS world: little-endian fields, entities by index, components by
// registered name. Archetype layout and component registration order never show through.
namespace chora {

using Bytes = std::vector<std::uint8_t>;

class Writer {
public:
    explicit Writer(Bytes& out) : out_(out) {}
    template <typename T>
    void operator()(const T& v) {
        if constexpr (std::is_same_v<T, bool>) {
            out_.push_back(v ? 1 : 0);
        } else if constexpr (std::is_enum_v<T>) {
            (*this)(static_cast<std::underlying_type_t<T>>(v));
        } else if constexpr (std::is_floating_point_v<T>) {
            static_assert(sizeof(T) == 8 || sizeof(T) == 4);
            using U = std::conditional_t<sizeof(T) == 8, std::uint64_t, std::uint32_t>;
            U bits;
            const T canon = v == T(0) ? T(0) : v; // -0.0 and +0.0 are one state
            std::memcpy(&bits, &canon, sizeof bits);
            (*this)(bits);
        } else {
            static_assert(std::is_integral_v<T>);
            const auto u = static_cast<std::make_unsigned_t<T>>(v);
            for (std::size_t i = 0; i < sizeof(T); ++i) out_.push_back(static_cast<std::uint8_t>(u >> (8 * i)));
        }
    }
    template <typename T>
    void operator()(const std::vector<T>& v) {
        (*this)(static_cast<std::uint64_t>(v.size()));
        for (const T& e : v) (*this)(e);
    }

private:
    Bytes& out_;
};

class Reader {
public:
    Reader(const std::uint8_t* p, std::size_t n) : p_(p), end_(p + n) {}
    template <typename T>
    void operator()(T& v) {
        if constexpr (std::is_same_v<T, bool>) {
            v = take(1)[0] != 0;
        } else if constexpr (std::is_enum_v<T>) {
            std::underlying_type_t<T> u;
            (*this)(u);
            v = static_cast<T>(u);
        } else if constexpr (std::is_floating_point_v<T>) {
            std::conditional_t<sizeof(T) == 8, std::uint64_t, std::uint32_t> bits;
            (*this)(bits);
            std::memcpy(&v, &bits, sizeof v);
        } else {
            const std::uint8_t* b = take(sizeof(T));
            std::make_unsigned_t<T> u = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i)
                u = static_cast<std::make_unsigned_t<T>>(u | (static_cast<std::make_unsigned_t<T>>(b[i]) << (8 * i)));
            v = static_cast<T>(u);
        }
    }
    template <typename T>
    void operator()(std::vector<T>& v) {
        std::uint64_t n;
        (*this)(n);
        if (n > static_cast<std::uint64_t>(end_ - p_)) throw Error("rewind.corrupt", "snapshot is truncated");
        v.resize(static_cast<std::size_t>(n));
        for (T& e : v) (*this)(e);
    }

private:
    const std::uint8_t* take(std::size_t n) {
        if (static_cast<std::size_t>(end_ - p_) < n) throw Error("rewind.corrupt", "snapshot is truncated");
        const std::uint8_t* r = p_;
        p_ += n;
        return r;
    }
    const std::uint8_t* p_;
    const std::uint8_t* end_;
};

// A component is any default-constructible T with `template <class V> void fields(V& v)`.
class WorldCodec {
public:
    using Registry = IKore::ecs::Registry;
    using Entity = IKore::ecs::Entity;

    template <typename T>
    WorldCodec& component(std::string name) {
        for (const Entry& e : entries_)
            if (e.name == name) throw Error("rewind.duplicate_component", name);
        Entry entry;
        entry.name = std::move(name);
        entry.has = [](const Registry& r, Entity e) { return r.has<T>(e); };
        entry.write = [](const Registry& r, Entity e, Writer& w) { const_cast<T&>(r.get<T>(e)).fields(w); };
        entry.read = [](Registry& r, Entity e, Reader& in) {
            T value{};
            value.fields(in);
            r.add<T>(e, std::move(value));
        };
        entries_.push_back(std::move(entry));
        std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
        return *this;
    }

    void encode(const Registry& reg, Bytes& out) const {
        Writer w(out);
        const Registry::EntityTable table = reg.entityTable();
        w(table.generations);
        w(table.live);
        w(table.recycled);
        w(static_cast<std::uint32_t>(entries_.size()));
        for (const Entry& c : entries_) {
            w(static_cast<std::uint32_t>(c.name.size()));
            for (char ch : c.name) w(static_cast<std::uint8_t>(ch));
            for (std::uint32_t i = 0; i < table.live.size(); ++i) {
                if (!table.live[i]) continue;
                const Entity e{i, table.generations[i]};
                const bool has = c.has(reg, e);
                w(has);
                if (has) c.write(reg, e, w);
            }
        }
    }

    void decode(Reader& in, Registry& reg) const {
        Registry::EntityTable table;
        in(table.generations);
        in(table.live);
        in(table.recycled);
        if (table.live.size() != table.generations.size()) throw Error("rewind.corrupt", "entity table mismatch");
        reg.resetTo(table);
        std::uint32_t n;
        in(n);
        if (n != entries_.size()) throw Error("rewind.corrupt", "component set mismatch");
        for (const Entry& c : entries_) {
            std::uint32_t len;
            in(len);
            if (len != c.name.size()) throw Error("rewind.corrupt", "component set mismatch");
            for (char expected : c.name) {
                std::uint8_t ch;
                in(ch);
                if (ch != static_cast<std::uint8_t>(expected)) throw Error("rewind.corrupt", "component set mismatch");
            }
            for (std::uint32_t i = 0; i < table.live.size(); ++i) {
                if (!table.live[i]) continue;
                bool has;
                in(has);
                if (has) c.read(reg, Entity{i, table.generations[i]}, in);
            }
        }
    }

private:
    struct Entry {
        std::string name;
        std::function<bool(const Registry&, Entity)> has;
        std::function<void(const Registry&, Entity, Writer&)> write;
        std::function<void(Registry&, Entity, Reader&)> read;
    };
    std::vector<Entry> entries_;
};

// Entities holding T in index order. Systems whose result depends on order iterate this, not a view.
template <typename T>
std::vector<IKore::ecs::Entity> canonicalOrder(IKore::ecs::Registry& reg) {
    std::vector<IKore::ecs::Entity> out;
    reg.view<T>().each([&](IKore::ecs::Entity e, T&) { out.push_back(e); });
    std::sort(out.begin(), out.end(), [](auto a, auto b) { return a.index < b.index; });
    return out;
}

} // namespace chora
