#ifndef WORKERLET_WORKER_EMBED_H
#define WORKERLET_WORKER_EMBED_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Single-binary worker embedding entrypoints (for in-tree CMake consumers
 * linking workerlet::worker_core alongside workerlet::runtime).
 *
 * Place at the top of the host executable's main():
 *
 *   if (workerlet_is_worker_cli(argc, argv)) {
 *       return workerlet_worker_cli_main(argc, argv);
 *   }
 *
 * Point workerlet_worker_config.worker_path at the host executable itself so the
 * spawned child enters the isolated OS strict sandbox without shipping a
 * separate workerlet-core binary on disk.
 */
int workerlet_is_worker_cli(int argc, char** argv);
int workerlet_worker_cli_main(int argc, char** argv);

#ifdef __cplusplus
}
#endif

#endif
