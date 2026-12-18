#ifndef CAPSID_RUNTIME_SANDBOXED_COMPILE_H
#define CAPSID_RUNTIME_SANDBOXED_COMPILE_H

#include "capsid/runtime.h"

#include <atomic>

namespace capsid {

// Host shutdown must interrupt both pipe I/O and the wait for process exit.
capsid_result compile_module_bytecode(const capsid_compile_options* options, const uint8_t* source,
                                      size_t source_size, capsid_compile_result* out_result,
                                      const std::atomic<bool>* stop_requested);

} // namespace capsid

#endif
