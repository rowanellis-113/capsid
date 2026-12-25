#ifndef WORKERLET_RUNTIME_SANDBOXED_COMPILE_H
#define WORKERLET_RUNTIME_SANDBOXED_COMPILE_H

#include "workerlet/runtime.h"

#include <atomic>

namespace workerlet {

// Host shutdown must interrupt both pipe I/O and the wait for process exit.
workerlet_result compile_module_bytecode(const workerlet_compile_options* options,
                                         const uint8_t* source, size_t source_size,
                                         workerlet_compile_result* out_result,
                                         const std::atomic<bool>* stop_requested);

} // namespace workerlet

#endif
