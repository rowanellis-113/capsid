#ifndef WORKERLET_WORKER_LAZY_GLOBAL_H
#define WORKERLET_WORKER_LAZY_GLOBAL_H

extern "C" {
#include "quickjs.h"
}

namespace workerlet {
namespace worker {

inline JSValue js_define_lazy_global(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 3 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
        return JS_ThrowTypeError(ctx, "invalid lazy global");
    }
    JSAtom name = JS_ValueToAtom(ctx, argv[0]);
    if (name == JS_ATOM_NULL) {
        return JS_EXCEPTION;
    }
    const int flags = JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE |
                      (JS_ToBool(ctx, argv[2]) ? JS_PROP_ENUMERABLE : 0);
    const int result = JS_DefineLazyGlobal(ctx, name, argv[1], flags);
    JS_FreeAtom(ctx, name);
    return result < 0 ? JS_EXCEPTION : JS_UNDEFINED;
}

} // namespace worker
} // namespace workerlet

#endif
