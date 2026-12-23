#pragma once

#include "chora/core/error.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// The Arrow C Data Interface (https://arrow.apache.org/docs/format/CDataInterface.html). It passes column
// buffers between libraries by pointer. Reading Parquet or IPC files is not the core's job: pyarrow does that
// and hands its buffers over here.
extern "C" {
#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
#define ARROW_FLAG_NULLABLE 2
struct ArrowSchema {
    const char* format;
    const char* name;
    const char* metadata;
    int64_t flags;
    int64_t n_children;
    struct ArrowSchema** children;
    struct ArrowSchema* dictionary;
    void (*release)(struct ArrowSchema*);
    void* private_data;
};
struct ArrowArray {
    int64_t length;
    int64_t null_count;
    int64_t offset;
    int64_t n_buffers;
    int64_t n_children;
    const void** buffers;
    struct ArrowArray** children;
    struct ArrowArray* dictionary;
    void (*release)(struct ArrowArray*);
    void* private_data;
};
#endif
#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream*, struct ArrowSchema* out);
    int (*get_next)(struct ArrowArrayStream*, struct ArrowArray* out);
    const char* (*get_last_error)(struct ArrowArrayStream*);
    void (*release)(struct ArrowArrayStream*);
    void* private_data;
};
#endif
}

namespace chora::arrow {

enum class Type { Float64, Float32, Int64, Int32, UInt64, UInt32, UInt8, Utf8, LargeUtf8 };

// One contiguous part of a column. It points into the producer's memory and keeps that memory alive.
struct Chunk {
    std::shared_ptr<const void> owner;
    Type type = Type::Float64;
    std::int64_t length = 0;
    const void* data = nullptr;           // the first value; for text, the first offset
    const char* text = nullptr;
    const std::uint8_t* valid = nullptr;  // null when nothing is missing
    std::int64_t validOffset = 0;

    bool isNull(std::int64_t i) const {
        if (!valid) return false;
        const std::int64_t bit = validOffset + i;
        return !(valid[bit >> 3] >> (bit & 7) & 1);
    }
    double number(std::int64_t i) const;
    std::string_view string(std::int64_t i) const;
};

struct Column {
    std::string name;
    Type type = Type::Float64;
    std::vector<Chunk> chunks;
    bool hasNulls() const;
};

struct Table {
    std::int64_t rows = 0;
    std::vector<Column> columns;
    const Column* find(const std::string& name) const;
    const Column& at(const std::string& name) const; // throws arrow.column
};

inline constexpr std::int64_t kMaxRows = 200'000'000;

// Takes over the stream and calls its release. Buffers are used in place. Refuses types it does not know,
// wrong buffer or child counts, negative lengths, missing buffers and text offsets that run backwards.
// The interface does not carry buffer sizes, so data from files must first pass the file reader's own
// validation (python/chora/table.py).
Table importStream(ArrowArrayStream* stream);

// A column to hand out: whoever holds the exported array keeps `owner` alive.
struct Output {
    std::string name;
    Type type;
    std::int64_t length;
    const void* data;
    std::shared_ptr<const void> owner;
};
template <typename T>
constexpr Type typeOf() {
    if constexpr (std::is_same_v<T, double>) return Type::Float64;
    else if constexpr (std::is_same_v<T, float>) return Type::Float32;
    else if constexpr (std::is_same_v<T, std::int64_t>) return Type::Int64;
    else if constexpr (std::is_same_v<T, std::int32_t>) return Type::Int32;
    else if constexpr (std::is_same_v<T, std::uint64_t>) return Type::UInt64;
    else if constexpr (std::is_same_v<T, std::uint32_t>) return Type::UInt32;
    else {
        static_assert(std::is_same_v<T, std::uint8_t>);
        return Type::UInt8;
    }
}
template <typename V>
Output output(std::string name, std::shared_ptr<const V> values) {
    using T = typename V::value_type;
    const T* data = values->data();
    const auto n = static_cast<std::int64_t>(values->size());
    return {std::move(name), typeOf<T>(), n, data, std::move(values)};
}
void exportStream(std::vector<Output> columns, ArrowArrayStream* out);

} // namespace chora::arrow
