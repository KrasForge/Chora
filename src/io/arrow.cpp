#include "chora/io/arrow.h"

#include <cerrno>
#include <cstring>

namespace chora::arrow {
namespace {

struct Known {
    const char* format;
    Type type;
    int size, buffers;
};
constexpr Known kKnown[] = {{"g", Type::Float64, 8, 2}, {"f", Type::Float32, 4, 2}, {"l", Type::Int64, 8, 2},  {"i", Type::Int32, 4, 2},     {"L", Type::UInt64, 8, 2},
                            {"I", Type::UInt32, 4, 2},  {"C", Type::UInt8, 1, 2},   {"u", Type::Utf8, 4, 3}, {"U", Type::LargeUtf8, 8, 3}};

const Known* known(const char* format) {
    for (const Known& k : kKnown)
        if (format && !std::strcmp(k.format, format)) return &k;
    return nullptr;
}
const Known& known(Type type) {
    for (const Known& k : kKnown)
        if (k.type == type) return k;
    throw Error("arrow.type", "unknown type");
}

template <typename T>
struct Hold { // releases what the producer gave out
    T value{};
    ~Hold() {
        if (value.release) value.release(&value);
    }
};

template <typename O>
void checkOffsets(const void* data, std::int64_t n, const std::string& name) {
    const O* o = static_cast<const O*>(data);
    if (o[0] < 0) throw Error("arrow.offsets", "text column '" + name + "' has a negative offset");
    for (std::int64_t i = 0; i < n; ++i)
        if (o[i + 1] < o[i]) throw Error("arrow.offsets", "text column '" + name + "' has offsets that run backwards");
}

Chunk chunkOf(const ArrowArray& a, const ArrowArray& parent, const Known& k, const std::string& name, const std::shared_ptr<const void>& owner) {
    const auto bad = [&](const std::string& why) { return Error("arrow.invalid", "column '" + name + "' " + why); };
    if (a.length < 0 || a.offset < 0 || a.offset > kMaxRows || a.length > kMaxRows) throw bad("has an impossible length");
    if (a.n_buffers != k.buffers || !a.buffers) throw bad("has a wrong number of buffers");
    if (parent.offset + parent.length > a.length) throw bad("is shorter than its table");
    if (a.null_count < -1 || a.null_count > a.length) throw bad("has an impossible null count");
    Chunk c;
    c.owner = owner;
    c.type = k.type;
    c.length = parent.length;
    const std::int64_t first = a.offset + parent.offset;
    if (a.null_count != 0 && a.buffers[0]) {
        c.valid = static_cast<const std::uint8_t*>(a.buffers[0]);
        c.validOffset = first;
    } else if (a.null_count > 0) {
        throw bad("counts missing values but does not mark them");
    }
    if (c.length == 0) return c;
    if (!a.buffers[1]) throw bad("has no values");
    c.data = static_cast<const char*>(a.buffers[1]) + first * k.size;
    if (reinterpret_cast<std::uintptr_t>(c.data) % static_cast<std::uintptr_t>(k.size)) throw bad("is not aligned");
    if (k.buffers == 3) {
        if (k.type == Type::Utf8) checkOffsets<std::int32_t>(c.data, c.length, name);
        else checkOffsets<std::int64_t>(c.data, c.length, name);
        c.text = static_cast<const char*>(a.buffers[2]);
        const std::int64_t end = k.type == Type::Utf8 ? static_cast<const std::int32_t*>(c.data)[c.length] : static_cast<const std::int64_t*>(c.data)[c.length];
        if (!c.text && end > 0) throw bad("has no text");
    }
    return c;
}

} // namespace

double Chunk::number(std::int64_t i) const {
    switch (type) {
    case Type::Float64: return static_cast<const double*>(data)[i];
    case Type::Float32: return static_cast<double>(static_cast<const float*>(data)[i]);
    case Type::Int64: return static_cast<double>(static_cast<const std::int64_t*>(data)[i]);
    case Type::Int32: return static_cast<const std::int32_t*>(data)[i];
    case Type::UInt64: return static_cast<double>(static_cast<const std::uint64_t*>(data)[i]);
    case Type::UInt32: return static_cast<const std::uint32_t*>(data)[i];
    case Type::UInt8: return static_cast<const std::uint8_t*>(data)[i];
    default: throw Error("arrow.type", "text is not a number");
    }
}

std::string_view Chunk::string(std::int64_t i) const {
    if (type == Type::Utf8) {
        const auto* o = static_cast<const std::int32_t*>(data);
        return {text + o[i], static_cast<std::size_t>(o[i + 1] - o[i])};
    }
    if (type == Type::LargeUtf8) {
        const auto* o = static_cast<const std::int64_t*>(data);
        return {text + o[i], static_cast<std::size_t>(o[i + 1] - o[i])};
    }
    throw Error("arrow.type", "a number is not text");
}

bool Column::hasNulls() const {
    for (const Chunk& c : chunks)
        for (std::int64_t i = 0; c.valid && i < c.length; ++i)
            if (c.isNull(i)) return true;
    return false;
}

const Column* Table::find(const std::string& name) const {
    for (const Column& c : columns)
        if (c.name == name) return &c;
    return nullptr;
}
const Column& Table::at(const std::string& name) const {
    if (const Column* c = find(name)) return *c;
    throw Error("arrow.column", "the table has no column '" + name + "'");
}

Table importStream(ArrowArrayStream* given) {
    Hold<ArrowArrayStream> stream;
    std::swap(stream.value, *given); // the caller's struct is now marked as released
    if (!stream.value.release) throw Error("arrow.invalid", "the stream was already used");
    const auto fail = [&]() {
        const char* why = stream.value.get_last_error ? stream.value.get_last_error(&stream.value) : nullptr;
        return Error("arrow.stream", why ? std::string(why).substr(0, 300) : "the producer failed");
    };
    Hold<ArrowSchema> schema;
    if (stream.value.get_schema(&stream.value, &schema.value)) throw fail();
    const ArrowSchema& s = schema.value;
    if (!s.format || std::strcmp(s.format, "+s") != 0 || s.n_children < 0 || s.n_children > 4096 || (s.n_children && !s.children)) throw Error("arrow.invalid", "the stream does not hold tables");
    Table table;
    std::vector<const Known*> types;
    for (std::int64_t i = 0; i < s.n_children; ++i) {
        const ArrowSchema* f = s.children[i];
        if (!f) throw Error("arrow.invalid", "a column has no type");
        const std::string name = f->name ? f->name : "";
        const Known* k = f->dictionary ? nullptr : known(f->format);
        if (!k) throw Error("arrow.type", "column '" + name + "' has type '" + (f->dictionary ? "dictionary" : f->format ? f->format : "") + "', which is not supported");
        if (table.find(name)) throw Error("arrow.duplicate", "column '" + name + "' exists twice");
        table.columns.push_back({name, k->type, {}});
        types.push_back(k);
    }
    for (;;) {
        auto batch = std::make_shared<Hold<ArrowArray>>();
        if (stream.value.get_next(&stream.value, &batch->value)) throw fail();
        const ArrowArray& a = batch->value;
        if (!a.release) return table;
        if (a.n_children != s.n_children || (a.n_children && !a.children)) throw Error("arrow.invalid", "a batch has other columns than its table");
        if (a.length < 0 || a.offset < 0 || a.offset > kMaxRows || a.length > kMaxRows - table.rows) throw Error("arrow.rows", "a table has at most " + std::to_string(kMaxRows) + " rows");
        if (a.null_count > 0) throw Error("arrow.invalid", "whole rows are missing");
        table.rows += a.length;
        for (std::size_t i = 0; i < types.size(); ++i) {
            if (!a.children[i]) throw Error("arrow.invalid", "a batch lacks a column");
            table.columns[i].chunks.push_back(chunkOf(*a.children[i], a, *types[i], table.columns[i].name, batch));
        }
    }
}

// --- Export ---------------------------------------------------------------------------------------
namespace {

struct SchemaPart {
    std::vector<Output> columns; // for the names
    std::vector<ArrowSchema> fields;
    std::vector<ArrowSchema*> pointers;
};
struct ArrayPart {
    std::vector<Output> columns; // keeps the buffers alive
    std::vector<ArrowArray> arrays;
    std::vector<ArrowArray*> pointers;
    std::vector<const void*> buffers;
};
struct StreamPart {
    std::vector<Output> columns;
    bool done = false;
};

void noRelease(ArrowSchema* s) { s->release = nullptr; }
// A consumer may move a child out and release it on its own, so each child holds its buffer too.
struct ChildPart {
    std::shared_ptr<const void> owner;
    const void* buffers[2];
};
void releaseChild(ArrowArray* a) {
    delete static_cast<ChildPart*>(a->private_data);
    a->release = nullptr;
}

int getSchema(ArrowArrayStream* stream, ArrowSchema* out) {
    auto* part = new SchemaPart{static_cast<StreamPart*>(stream->private_data)->columns, {}, {}};
    part->fields.resize(part->columns.size());
    for (std::size_t i = 0; i < part->columns.size(); ++i) {
        const Output& c = part->columns[i];
        part->fields[i] = {known(c.type).format, c.name.c_str(), nullptr, 0, 0, nullptr, nullptr, noRelease, nullptr};
        part->pointers.push_back(&part->fields[i]);
    }
    *out = {"+s", "", nullptr, 0, static_cast<std::int64_t>(part->fields.size()), part->pointers.data(), nullptr,
            [](ArrowSchema* s) {
                delete static_cast<SchemaPart*>(s->private_data);
                s->release = nullptr;
            },
            part};
    return 0;
}

int getNext(ArrowArrayStream* stream, ArrowArray* out) {
    auto* from = static_cast<StreamPart*>(stream->private_data);
    *out = ArrowArray{};
    if (from->done) return 0;
    from->done = true;
    auto* part = new ArrayPart{from->columns, {}, {}, {nullptr}};
    const std::int64_t rows = part->columns.empty() ? 0 : part->columns[0].length;
    part->arrays.resize(part->columns.size());
    for (std::size_t i = 0; i < part->columns.size(); ++i) {
        auto* child = new ChildPart{part->columns[i].owner, {nullptr, part->columns[i].data}};
        part->arrays[i] = {rows, 0, 0, 2, 0, child->buffers, nullptr, nullptr, releaseChild, child};
        part->pointers.push_back(&part->arrays[i]);
    }
    *out = {rows, 0, 0, 1, static_cast<std::int64_t>(part->arrays.size()), part->buffers.data(), part->pointers.data(), nullptr,
            [](ArrowArray* a) {
                auto* p = static_cast<ArrayPart*>(a->private_data);
                for (ArrowArray* c : p->pointers)
                    if (c->release) c->release(c);
                delete p;
                a->release = nullptr;
            },
            part};
    return 0;
}

} // namespace

void exportStream(std::vector<Output> columns, ArrowArrayStream* out) {
    for (const Output& c : columns) {
        if (c.length != columns[0].length) throw Error("arrow.invalid", "the columns differ in length");
        if (known(c.type).buffers != 2) throw Error("arrow.type", "only numbers are exported");
    }
    *out = {getSchema, getNext, [](ArrowArrayStream*) -> const char* { return nullptr; },
            [](ArrowArrayStream* s) {
                delete static_cast<StreamPart*>(s->private_data);
                s->release = nullptr;
            },
            new StreamPart{std::move(columns)}};
}

} // namespace chora::arrow
