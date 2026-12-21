#ifndef CAPSID_WORKER_NODE_ZLIB_H
#define CAPSID_WORKER_NODE_ZLIB_H

#include <quickjs.h>

namespace capsid {
namespace worker {

// Installs native hardened miniz helpers (zlibProcess, zlibCrc32) onto the
// private node_compat native bridge object (never exposed on globalThis).
bool install_node_zlib_natives(JSContext* ctx, JSValue native_obj);

} // namespace worker
} // namespace capsid

#endif // CAPSID_WORKER_NODE_ZLIB_H
