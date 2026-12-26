#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "quickjs-turbo.h"
}

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

int32_t eval_int32(JSContext* ctx, const char* code) {
    JSValue val = JS_Eval(ctx, code, std::strlen(code), "<turbo-test>", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(val), "JS_Eval threw an unexpected exception");
    int32_t out = 0;
    require(JS_ToInt32(ctx, &out, val) == 0, "JS_ToInt32 failed");
    JS_FreeValue(ctx, val);
    return out;
}

void check_lazy_globals() {
    JSRuntime* rt = JS_NewRuntime();
    require(rt != nullptr, "lazy global runtime failed");
    JSContext* ctx = JS_NewContext(rt);
    require(ctx != nullptr, "lazy global context failed");
    const char source[] = R"JS(
        (name => {
            globalThis.calls = (globalThis.calls || 0) + 1;
            if (name === 'Retry' && calls === 1) throw new Error('first attempt');
            if (name === 'Recursive') return globalThis.Recursive;
            if (name === 'Replaced') {
                delete globalThis.Replaced;
                globalThis.Replaced = 23;
                return 42;
            }
            for (let i = 0; i < 64; ++i) globalThis['test' + i] = i;
            return { name };
        })
    )JS";
    JSValue loader = JS_Eval(ctx, source, sizeof(source) - 1, "loader", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsFunction(ctx, loader), "compiling global initializer failed");
    const char* names[] = {"Retry", "Deleted", "Recursive", "Untouched", "Replaced"};
    for (auto name : names) {
        JSAtom prop = JS_NewAtom(ctx, name);
        require(JS_DefineLazyGlobal(ctx, prop, loader, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE) > 0,
                "registering lazy global failed");
        JS_FreeAtom(ctx, prop);
    }
    JS_FreeValue(ctx, loader);
    JS_RunGC(rt);
    require(eval_int32(ctx, R"JS(
        (() => {
            if (!Reflect.ownKeys(globalThis).includes('Retry') ||
                !Object.hasOwn(globalThis, 'Untouched') ||
                !delete globalThis.Deleted || 'Deleted' in globalThis || globalThis.calls) return 0;
            try { void Retry; return 0; } catch (e) { if (e.message !== 'first attempt') return 0; }
            const d = Object.getOwnPropertyDescriptor(globalThis, 'Retry');
            if (!d.writable || !d.configurable || d.enumerable || d.value !== Retry ||
                Retry.name !== 'Retry' || calls !== 2) return 0;
            try { void Recursive; return 0; } catch (e) { if (!(e instanceof TypeError)) return 0; }
            if (Replaced !== 23 || globalThis.Replaced !== 23) return 0;
            Retry = 17;
            return Retry;
        })()
    )JS") == 17,
            "lazy data property or retry contract failed");
    JS_FreeContext(ctx);
    JS_RunGC(rt);
    JS_FreeRuntime(rt);
}

void check_released_entry(bool async) {
    const char* source =
        async ? "const x = await Promise.resolve(42); class Cold { method() {} } export { x };"
              : "const x = 42; class Cold { method() {} } export { x };";
    JSRuntime* rt = JS_NewRuntime();
    require(rt != nullptr, "entry retention runtime failed");
    JSContext* ctx = JS_NewContext(rt);
    require(ctx != nullptr, "entry retention context failed");
    JSValue compiled = JS_Eval(ctx, source, std::strlen(source), "workerlet:release",
                               JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    require(!JS_IsException(compiled), "entry compilation failed");
    size_t len = 0;
    uint8_t* image = QJS_WriteLazyBytecode(ctx, &len, compiled, JS_WRITE_OBJ_BYTECODE);
    require(image != nullptr, "entry serialization failed");
    JS_FreeValue(ctx, compiled);
    JS_FreeContext(ctx);
    ctx = JS_NewContext(rt);
    require(ctx != nullptr, "entry reader context failed");
    int releases = 0;
    const auto release = [](void* state, const uint8_t*, size_t) { ++*static_cast<int*>(state); };
    JSValue module =
        QJS_ReadLazyBytecode(ctx, image, len, release, &releases, JS_READ_OBJ_BYTECODE);
    require(JS_VALUE_GET_TAG(module) == JS_TAG_MODULE && JS_ResolveModule(ctx, module) == 0,
            "entry module resolution failed");
    JSValue result = JS_EvalFunction(ctx, JS_DupValue(ctx, module));
    JSContext* job = nullptr;
    while (JS_IsJobPending(rt))
        require(JS_ExecutePendingJob(rt, &job) > 0, "entry job failed");
    require(JS_PromiseState(ctx, result) == JS_PROMISE_FULFILLED, "entry evaluation failed");
    JS_FreeValue(ctx, result);
    JS_RunGC(rt);
    require(releases == 1, "unreachable module locals pinned the image after evaluation");
    JSValue ns = JS_GetModuleNamespace(ctx, static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module)));
    JSValue value = JS_GetPropertyStr(ctx, ns, "x");
    require(JS_VALUE_GET_TAG(value) == JS_TAG_INT && JS_VALUE_GET_INT(value) == 42,
            "released module lost its live export");
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, ns);
    JS_FreeValue(ctx, module);
    JS_FreeContext(ctx);
    JS_RunGC(rt);
    require(releases == 1, "module image was released twice");
    js_free_rt(rt, image);
    JS_FreeRuntime(rt);
}

void check_class_methods(JSContext* ctx) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue cls = JS_GetPropertyStr(ctx, global, "Subject");
    JSValue proto = JS_GetPropertyStr(ctx, cls, "prototype");
    require(JS_IsObject(proto), "missing class prototype");
    JSMemoryUsage before{}, loaded{}, again{};
    JS_ComputeMemoryUsage(rt, &before);
    JSValue first = JS_GetPropertyStr(ctx, proto, "triple");
    require(JS_IsFunction(ctx, first), "expected a class method");
    JS_ComputeMemoryUsage(rt, &loaded);
    JS_RunGC(rt);
    JSValue second = JS_GetPropertyStr(ctx, proto, "triple");
    JS_ComputeMemoryUsage(rt, &again);
    require(JS_IsStrictEqual(ctx, first, second), "class method identity changed");
    require(loaded.js_func_count == before.js_func_count + 1 &&
                again.js_func_count == loaded.js_func_count,
            "expected a single function stub on first method access");
    JSAtom retry = JS_NewAtom(ctx, "retry");
    require(retry != JS_ATOM_NULL, "missing method atom");
    JS_SetMemoryLimit(rt, 1);
    JSValue failed = JS_GetProperty(ctx, proto, retry);
    JS_SetMemoryLimit(rt, static_cast<size_t>(-1));
    require(JS_IsException(failed) && JS_HasException(ctx), "expected method allocation failure");
    JS_FreeValue(ctx, JS_GetException(ctx));
    JSValue recovered = JS_GetProperty(ctx, proto, retry);
    require(JS_IsFunction(ctx, recovered), "failed lookup discarded the pending method");
    JS_FreeValue(ctx, recovered);
    JS_FreeAtom(ctx, retry);
    JS_FreeValue(ctx, first);
    JS_FreeValue(ctx, second);
    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, cls);
    JS_FreeValue(ctx, global);
    require(eval_int32(ctx, R"JS(
        (() => {
            const p = Subject.prototype;
            const d = Object.getOwnPropertyDescriptor(p, 'inherited');
            if (d.enumerable || !d.configurable || !d.writable || d.value !== p.inherited ||
                d.value.name !== 'inherited' || d.value.length !== 1) return 1;
            if (p.triple.toString() !== 'triple(x) { return x * 3; }' ||
                p.triple(14) !== 42 || d.value.call({base: 10}, 2) !== 12) return 2;
            if (Subject.answer(6) !== 42 || new Subject().capture() !== 41) return 3;
            if (!delete p.drop || 'drop' in p) return 4;
            p.replace = 7;
            if (p.replace !== 7 || p.duplicate() !== 2 || p.key !== 5) return 5;
            Object.freeze(p);
            if (Object.getOwnPropertyDescriptor(p, 'frozen').writable ||
                p.frozen() !== 9 || p.computed() !== 11) return 6;
            return 0;
        })()
    )JS") == 0,
            "class method descriptor, source, super, or capture changed");
}

void check_method_shapes(JSContext* ctx) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue classes = JS_GetPropertyStr(ctx, global, "Peers");
    JSMemoryUsage before{}, after{};
    JS_RunGC(rt);
    JS_ComputeMemoryUsage(rt, &before);
    for (uint32_t i = 0; i < 4; ++i) {
        JSValue cls = JS_GetPropertyUint32(ctx, classes, i);
        JSValue proto = JS_GetPropertyStr(ctx, cls, "prototype");
        // Equal final layouts must converge even when lookup order differs.
        for (uint32_t j = 0; j < 2; ++j) {
            JSValue fn = JS_GetPropertyStr(ctx, proto, (i + j) % 2 ? "left" : "right");
            require(JS_IsFunction(ctx, fn), "missing peer method");
            JS_FreeValue(ctx, fn);
        }
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, cls);
    }
    JS_RunGC(rt);
    JS_ComputeMemoryUsage(rt, &after);
    require(after.shape_count <= before.shape_count + 1,
            "resolved methods retained private shapes");
    JS_FreeValue(ctx, classes);
    JS_FreeValue(ctx, global);
    require(eval_int32(ctx, R"JS(
        (() => {
            const [a, b, c, d] = Peers.map(C => C.prototype);
            if (a.left === b.left || a.left() !== 1 || b.left() !== 3) return 1;
            const read = x => x.right();
            for (let i = 0; i < 64; ++i) if (read(d) !== 8) return 2;
            a.right = () => 42;
            delete b.right;
            Object.freeze(c);
            d.extra = 1;
            if (read(a) !== 42 || 'right' in b || read(c) !== 6 || read(d) !== 8) return 3;
            const desc = Object.getOwnPropertyDescriptor(d, 'right');
            return !desc.writable || !desc.configurable || desc.enumerable || 'extra' in c ? 4 : 0;
        })()
    )JS") == 0,
            "shared method layouts changed class identity or mutation semantics");
}

void check_lazy_module(bool owned) {
    static const char source[] = R"JS(
        export let value = await Promise.resolve(40);
        export function cold() { return ++value; }
        export function unused() { return 'still lazy'; }
        globalThis.Peers = [
            class { left() { return 1; } right() { return 2; } },
            class { left() { return 3; } right() { return 4; } },
            class { left() { return 5; } right() { return 6; } },
            class { left() { return 7; } right() { return 8; } },
        ];
        class Parent { plus(x) { return this.base + x; } }
        globalThis.Subject = class extends Parent {
            triple(x) { return x * 3; }
            inherited(x) { return super.plus(x); }
            static answer(x) { return x * 7; }
            capture() { return value; }
            retry() {}
            drop() {}
            replace() {}
            duplicate() { return 1; }
            duplicate() { return 2; }
            get key() { return 5; }
            frozen() { return 9; }
            ['computed']() { return 11; }
        };
    )JS";
    JSRuntime* rt = JS_NewRuntime();
    require(rt != nullptr, "lazy module runtime failed");
    JSContext* ctx = JS_NewContext(rt);
    require(ctx != nullptr, "module compiler context failed");
    QJS_SetImmutableSource(rt, source, sizeof(source) - 1);
    JSValue compiled = JS_Eval(ctx, source, sizeof(source) - 1, "workerlet:lazy",
                               JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    require(!JS_IsException(compiled), "module compilation failed");
    size_t len = 0;
    uint8_t* image = QJS_WriteLazyBytecode(ctx, &len, compiled,
                                           JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_SOURCE_OFFSETS);
    JS_FreeValue(ctx, compiled);
    require(image && len > 32 && std::memcmp(image, "QBC\0\2\0\0\0", 8) == 0,
            "expected a QBC v2 module");
    JS_FreeContext(ctx);
    ctx = JS_NewContext(rt);
    require(ctx != nullptr, "module reader context failed");
    int releases = 0;
    const auto release = [](void* state, const uint8_t*, size_t) { ++*static_cast<int*>(state); };
    JSValue truncated =
        QJS_ReadLazyBytecode(ctx, image, 32, release, &releases, JS_READ_OBJ_BYTECODE);
    require(JS_IsException(truncated) && releases == 1, "truncated image was not released");
    JS_FreeValue(ctx, JS_GetException(ctx));
    QJS_BeginStartupGCWindow(rt, 8 * 1024 * 1024);
    const size_t startup_threshold = JS_GetGCThreshold(rt);
    JSValue module =
        owned ? JS_ReadObject(ctx, image, len, JS_READ_OBJ_BYTECODE)
              : QJS_ReadLazyBytecode(ctx, image, len, release, &releases, JS_READ_OBJ_BYTECODE);
    if (owned) {
        js_free_rt(rt, image);
        image = nullptr;
    }
    require(JS_VALUE_GET_TAG(module) == JS_TAG_MODULE, "lazy module descriptor missing");
    require(JS_ResolveModule(ctx, module) == 0, "lazy module resolution failed");
    JSValue result = JS_EvalFunction(ctx, JS_DupValue(ctx, module));
    JSContext* job_ctx = nullptr;
    while (JS_IsJobPending(rt)) {
        require(JS_ExecutePendingJob(rt, &job_ctx) > 0, "top-level await job failed");
    }
    require(JS_PromiseState(ctx, result) == JS_PROMISE_FULFILLED, "top-level await failed");
    JS_FreeValue(ctx, result);
    QJS_EndStartupGCWindow(rt);
    require(JS_GetGCThreshold(rt) < startup_threshold, "startup GC threshold was not restored");
    JSValue ns = JS_GetModuleNamespace(ctx, static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module)));
    JS_FreeValue(ctx, module);
    JS_RunGC(rt);
    QJSLazyBytecodeStats before{}, after{};
    QJS_GetLazyBytecodeStats(rt, &before);
    require(before.funcs_materialized < before.funcs_total && releases == 1,
            "unused exports should retain their lazy image after GC");
    JSValue cold = JS_GetPropertyStr(ctx, ns, "cold");
    JSValue call = JS_Call(ctx, cold, JS_UNDEFINED, 0, nullptr);
    JSValue value = JS_GetPropertyStr(ctx, ns, "value");
    require(JS_VALUE_GET_TAG(call) == JS_TAG_INT && JS_VALUE_GET_INT(call) == 41 &&
                JS_VALUE_GET_TAG(value) == JS_TAG_INT && JS_VALUE_GET_INT(value) == 41,
            "lazy closure lost a live module binding");
    QJS_GetLazyBytecodeStats(rt, &after);
    require(after.funcs_materialized > before.funcs_materialized &&
                after.funcs_materialized < after.funcs_total,
            "cold export was not loaded on demand");
    // Later images may register a different source before the first lookup.
    QJS_SetImmutableSource(rt, "other", 5);
    check_method_shapes(ctx);
    check_class_methods(ctx);
    JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, call);
    JS_FreeValue(ctx, cold);
    JS_FreeValue(ctx, ns);
    JS_FreeContext(ctx);
    JS_RunGC(rt);
    require(releases == (owned ? 1 : 2), "unexpected module image release count");
    js_free_rt(rt, image);
    JS_FreeRuntime(rt);
}

} // namespace

int main() {
    // Apply workerlet's production density+performance defaults via the explicit
    // C API (no constructor priority race, no setenv mutation).
    QJSTurboOptions defaults;
    QJS_TurboOptionsInit(&defaults);
    defaults.own_bytecode_tail = QJS_TURBO_OFF;
    defaults.property_ic = QJS_TURBO_ON;
    defaults.property_ic_warmup = 12;
    require(QJS_SetTurboDefaults(&defaults) == 0, "QJS_SetTurboDefaults failed");

    JSRuntime* rt = JS_NewRuntime();
    require(rt != NULL, "JS_NewRuntime failed");
    JSContext* ctx = JS_NewContext(rt);
    require(ctx != NULL, "JS_NewContext failed");

    // 1. Verify structured diagnostics reflect workerlet's configuration.
    QJSTurboInfo info;
    std::memset(&info, 0, sizeof(info));
    info.struct_size = static_cast<uint32_t>(sizeof(info));
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo failed");
    require(info.api_version == QJS_TURBO_API_VERSION, "unexpected QJS_TURBO_API_VERSION");
    require(info.backend_name != NULL && info.backend_name[0] != '\0', "missing backend_name");
    require(info.own_bytecode_tail_on == 0, "own_bytecode_tail must be OFF (PIC-only mode)");
    require(info.property_ic_compiled == 1, "QJS_PROPERTY_IC must be compiled in");
    require(info.property_ic_enabled == 1, "property_ic must be enabled");
    require(info.property_ic_warmup == 12u, "property_ic_warmup must be 12");
    require(info.native_vm_active == info.native_vm_compiled,
            "compiled native ASM VM must be active");

#if !defined(WORKERLET_SANITIZER_BUILD)
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__) &&       \
    (__GNUC__ >= 13)
    require(info.backend == QJS_TURBO_BACKEND_LINUX_X86_64 && info.native_vm_active == 1,
            "expected active LINUX_X86_64 native ASM VM");
#elif defined(_WIN32) && defined(_M_X64) && defined(_MSC_VER)
    require(info.backend == QJS_TURBO_BACKEND_WIN_X86_64 && info.native_vm_active == 1,
            "expected active WIN_X86_64 native ASM VM");
#elif defined(__APPLE__) && defined(__x86_64__) && defined(__clang__)
    require(info.backend == QJS_TURBO_BACKEND_MACOS_X86_64 && info.native_vm_active == 1,
            "expected active MACOS_X86_64 native ASM VM");
#endif
#endif

    // Purge any IC slabs created during TJS runtime bootstrap before testing
    // cold-vs-hot warmup behavior.
    (void)JS_PurgePropertyIC(rt);
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo after bootstrap purge failed");
    require(info.property_ic_slab_count == 0 && info.property_ic_bytes == 0,
            "bootstrap purge must leave zero IC slabs");

    // 2. Cold functions (< 12 property misses) must allocate zero IC slabs.
    const char* cold_script =
        "(() => {"
        "  let sum = 0;"
        "  const obj = { a: 1, b: 2, c: 3 };"
        "  for (let i = 0; i < 40; i++) {"
        "    const fn = new Function('o', 'return o.a + o.b + o.c + ' + i + ';');"
        "    sum += fn(obj) + fn(obj);"
        "  }"
        "  return sum;"
        "})()";
    require(eval_int32(ctx, cold_script) > 0, "cold script evaluation failed");
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo after cold script failed");
    require(info.property_ic_slab_count == 0 && info.property_ic_bytes == 0,
            "cold functions below warmup threshold must allocate 0 IC bytes");

    // 3. Hot function (>= 12 misses) must warm up lazily and populate native PIC.
    const char* hot_script = "globalThis.__hotSum = function(o, n) {"
                             "  let s = 0;"
                             "  for (let i = 0; i < n; i++) s += o.x + o.y;"
                             "  return s;"
                             "};"
                             "__hotSum({ x: 3, y: 4 }, 200);";
    require(eval_int32(ctx, hot_script) == 1400, "hot script returned wrong sum");
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo after hot script failed");
    require(info.property_ic_slab_count >= 1 && info.property_ic_bytes > 0,
            "hot function must allocate Property IC slab after warmup");

    // 4. JS_PurgePropertyIC(rt) must reclaim live IC slabs and allow clean re-warming.
    const size_t reclaimed = JS_PurgePropertyIC(rt);
    require(reclaimed > 0, "JS_PurgePropertyIC must reclaim hot IC bytes");
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo after purge failed");
    require(info.property_ic_slab_count == 0 && info.property_ic_bytes == 0,
            "JS_PurgePropertyIC must leave 0 slabs and 0 bytes");

    require(eval_int32(ctx, "__hotSum({ x: 5, y: 6 }, 200);") == 2200,
            "hot function after purge returned wrong sum");
    require(QJS_GetTurboInfo(rt, &info) == 0, "QJS_GetTurboInfo after re-warm failed");
    require(info.property_ic_slab_count >= 1 && info.property_ic_bytes > 0,
            "hot function must re-warm IC after purge");

    // 5. Per-runtime isolation via JS_SetRuntimeTurboOptions.
    JSRuntime* rt2 = JS_NewRuntime();
    require(rt2 != NULL, "JS_NewRuntime failed");
    QJSTurboOptions rt2_opts;
    QJS_TurboOptionsInit(&rt2_opts);
    rt2_opts.property_ic = QJS_TURBO_OFF;
    require(JS_SetRuntimeTurboOptions(rt2, &rt2_opts) == 0, "JS_SetRuntimeTurboOptions failed");
    QJSTurboInfo info2;
    std::memset(&info2, 0, sizeof(info2));
    info2.struct_size = static_cast<uint32_t>(sizeof(info2));
    require(QJS_GetTurboInfo(rt2, &info2) == 0, "QJS_GetTurboInfo(rt2) failed");
    require(info2.property_ic_enabled == 0, "rt2 must have property_ic disabled");
    require(QJS_GetTurboInfo(rt, &info) == 0 && info.property_ic_enabled == 1,
            "rt1 must remain unaffected by rt2 options");
    JS_FreeRuntime(rt2);

    check_lazy_globals();
    check_released_entry(false);
    check_released_entry(true);
    check_lazy_module(false);
    check_lazy_module(true);

    std::printf(
        "QUICKJS_TURBO_INTEGRATION_OK backend=%s native=%u tail=%u warmup=%u reclaimed=%zu\n",
        info.backend_name, static_cast<unsigned>(info.native_vm_active),
        static_cast<unsigned>(info.own_bytecode_tail_on),
        static_cast<unsigned>(info.property_ic_warmup), reclaimed);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return 0;
}
