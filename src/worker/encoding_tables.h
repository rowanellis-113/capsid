#pragma once

#include <quickjs.h>

namespace workerlet {

// Installs read-only WHATWG Encoding Standard table lookup primitives onto
// tjs:internal/core so legacy single-byte and multibyte TextDecoder paths read
// directly from static .rodata without inflating bootstrap bytecode or JS heap.
bool install_encoding_tables(JSContext* ctx, JSValueConst core);

} // namespace workerlet
