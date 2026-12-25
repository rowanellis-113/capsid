#include "workerlet/runtime.h"

#include "build_identity.h"

workerlet_result workerlet_runtime_build_info(workerlet_build_info* out_info) {
    if (!out_info || out_info->struct_size != sizeof(*out_info) ||
        out_info->version != WORKERLET_BUILD_INFO_VERSION) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    out_info->runtime_version = WORKERLET_BUILD_RUNTIME_VERSION;
    out_info->abi_version = WORKERLET_BUILD_ABI_VERSION;
    out_info->fetchrpc_version = WORKERLET_BUILD_FETCHRPC_VERSION;
    out_info->quickjs_commit = WORKERLET_BUILD_QUICKJS_COMMIT;
    out_info->txiki_overlay_key = WORKERLET_BUILD_TXIKI_OVERLAY_KEY;
    out_info->txiki_overlay_manifest = WORKERLET_BUILD_TXIKI_OVERLAY_MANIFEST;
    out_info->bytecode_compile_flags = WORKERLET_BUILD_BYTECODE_COMPILE_FLAGS;
    out_info->target_architecture = WORKERLET_BUILD_TARGET_ARCHITECTURE;
    out_info->endianness = WORKERLET_BUILD_ENDIANNESS;
    out_info->pointer_width_bits = WORKERLET_BUILD_POINTER_WIDTH_BITS;
    out_info->bytecode_format_identity = WORKERLET_BUILD_BYTECODE_FORMAT_IDENTITY;
    out_info->capability_manifest_sha256 = WORKERLET_BUILD_CAPABILITY_MANIFEST_SHA256;
    out_info->compatibility_id = WORKERLET_BUILD_COMPATIBILITY_ID;
    out_info->build_id = WORKERLET_BUILD_BUILD_ID;
    out_info->workerlet_commit = WORKERLET_BUILD_WORKERLET_COMMIT;
    out_info->workerlet_tree_clean = WORKERLET_BUILD_TREE_CLEAN;
    out_info->provenance_dirty = WORKERLET_BUILD_PROVENANCE_DIRTY;
    out_info->compiler_id = WORKERLET_BUILD_COMPILER_ID;
    out_info->compiler_version = WORKERLET_BUILD_COMPILER_VERSION;
    out_info->target_triple = WORKERLET_BUILD_TARGET_TRIPLE;
    out_info->cmake_build_type = WORKERLET_BUILD_TYPE;
    out_info->build_feature_flags = WORKERLET_BUILD_FEATURE_FLAGS;
    return WORKERLET_OK;
}
