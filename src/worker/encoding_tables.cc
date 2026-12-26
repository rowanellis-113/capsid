#include "worker/encoding_tables.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace workerlet {
namespace {

#include "encoding_data/gb18030_ranges.inc"
#include "encoding_data/multibyte_indexes.inc"
#include "encoding_data/single_byte_indexes.inc"

constexpr std::size_t kSingleByteIndexCount =
    sizeof(kSingleByteIndexes) / sizeof(kSingleByteIndexes[0]);
constexpr std::size_t kGb18030RangeCount = sizeof(kGb18030Ranges) / sizeof(kGb18030Ranges[0]);
constexpr std::size_t kBig5AstralCount =
    sizeof(kMultibyteBig5Astral) / sizeof(kMultibyteBig5Astral[0]);

struct MultibyteTableView {
    const std::uint16_t* data;
    std::size_t length;
    bool has_big5_astral;
};

constexpr MultibyteTableView kMultibyteTables[] = {
    {kMultibyteIndexGb18030, sizeof(kMultibyteIndexGb18030) / sizeof(kMultibyteIndexGb18030[0]),
     false},
    {kMultibyteIndexBig5, sizeof(kMultibyteIndexBig5) / sizeof(kMultibyteIndexBig5[0]), true},
    {kMultibyteIndexJis0208, sizeof(kMultibyteIndexJis0208) / sizeof(kMultibyteIndexJis0208[0]),
     false},
    {kMultibyteIndexJis0212, sizeof(kMultibyteIndexJis0212) / sizeof(kMultibyteIndexJis0212[0]),
     false},
    {kMultibyteIndexEuckr, sizeof(kMultibyteIndexEuckr) / sizeof(kMultibyteIndexEuckr[0]), false},
};

constexpr std::size_t kMultibyteTableCount = sizeof(kMultibyteTables) / sizeof(kMultibyteTables[0]);

JSValue js_single_byte_index_id(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                                JSValueConst* argv) {
    if (argc < 1) {
        return JS_NewInt32(ctx, -1);
    }
    const char* name = JS_ToCString(ctx, argv[0]);
    if (name == nullptr) {
        return JS_EXCEPTION;
    }
    std::int32_t found = -1;
    for (std::size_t i = 0; i < kSingleByteIndexCount; ++i) {
        if (std::strcmp(kSingleByteIndexes[i].name, name) == 0) {
            found = static_cast<std::int32_t>(i);
            break;
        }
    }
    JS_FreeCString(ctx, name);
    return JS_NewInt32(ctx, found);
}

JSValue js_single_byte_code_point(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                                  JSValueConst* argv) {
    if (argc < 2) {
        return JS_NULL;
    }
    std::int64_t table_id = -1;
    std::int64_t offset = -1;
    if (JS_ToInt64(ctx, &table_id, argv[0]) < 0 || JS_ToInt64(ctx, &offset, argv[1]) < 0) {
        return JS_EXCEPTION;
    }
    if (table_id < 0 || static_cast<std::size_t>(table_id) >= kSingleByteIndexCount || offset < 0 ||
        offset >= 128) {
        return JS_NULL;
    }
    const std::uint16_t cp = kSingleByteIndexes[table_id].code_points[offset];
    if (cp == 0U) {
        return JS_NULL;
    }
    return JS_NewInt32(ctx, static_cast<std::int32_t>(cp));
}

JSValue js_multibyte_code_point(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                                JSValueConst* argv) {
    if (argc < 2) {
        return JS_NULL;
    }
    std::int64_t table_id = -1;
    std::int64_t pointer = -1;
    if (JS_ToInt64(ctx, &table_id, argv[0]) < 0 || JS_ToInt64(ctx, &pointer, argv[1]) < 0) {
        return JS_EXCEPTION;
    }
    if (table_id < 0 || static_cast<std::size_t>(table_id) >= kMultibyteTableCount) {
        return JS_NULL;
    }
    const MultibyteTableView& view = kMultibyteTables[table_id];
    if (pointer < 0 || static_cast<std::size_t>(pointer) >= view.length) {
        return JS_NULL;
    }
    const std::uint16_t raw = view.data[pointer];
    if (raw == 0U) {
        return JS_NULL;
    }
    if (view.has_big5_astral && raw >= 0xD800U && raw <= 0xDFFFU) {
        const std::size_t astral_idx = static_cast<std::size_t>(raw - 0xD800U);
        if (astral_idx >= kBig5AstralCount) {
            return JS_NULL;
        }
        return JS_NewInt32(ctx, static_cast<std::int32_t>(kMultibyteBig5Astral[astral_idx]));
    }
    return JS_NewInt32(ctx, static_cast<std::int32_t>(raw));
}

// WHATWG "index gb18030 ranges code point", including the 2005 exception.
JSValue js_gb18030_range_code_point(JSContext* ctx, JSValueConst /*this_val*/, int argc,
                                    JSValueConst* argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    std::int64_t pointer = -1;
    if (JS_ToInt64(ctx, &pointer, argv[0]) < 0) {
        return JS_EXCEPTION;
    }
    if (pointer < 0 || (pointer > 39419 && pointer < 189000) || pointer > 1237575) {
        return JS_NULL;
    }
    if (pointer == 7457) {
        return JS_NewInt32(ctx, 0xE7C7);
    }
    const std::uint32_t target = static_cast<std::uint32_t>(pointer);
    std::size_t low = 0;
    std::size_t high = kGb18030RangeCount;
    while (low + 1 < high) {
        const std::size_t middle = (low + high) >> 1;
        if (kGb18030Ranges[middle].pointer <= target) {
            low = middle;
        } else {
            high = middle;
        }
    }
    const std::uint32_t cp =
        kGb18030Ranges[low].code_point + (target - kGb18030Ranges[low].pointer);
    return JS_NewInt32(ctx, static_cast<std::int32_t>(cp));
}

bool set_cfunc(JSContext* ctx, JSValueConst target, const char* name, JSCFunction* fn, int length) {
    JSValue func = JS_NewCFunction(ctx, fn, name, length);
    if (JS_IsException(func)) {
        return false;
    }
    return JS_SetPropertyStr(ctx, target, name, func) >= 0;
}

} // namespace

bool install_encoding_tables(JSContext* ctx, JSValueConst core) {
    return set_cfunc(ctx, core, "workerletSingleByteIndexId", js_single_byte_index_id, 1) &&
           set_cfunc(ctx, core, "workerletSingleByteCodePoint", js_single_byte_code_point, 2) &&
           set_cfunc(ctx, core, "workerletMultibyteCodePoint", js_multibyte_code_point, 2) &&
           set_cfunc(ctx, core, "workerletGb18030RangeCodePoint", js_gb18030_range_code_point, 1);
}

} // namespace workerlet
