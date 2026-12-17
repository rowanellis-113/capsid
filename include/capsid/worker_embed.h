#ifndef CAPSID_WORKER_EMBED_H
#define CAPSID_WORKER_EMBED_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Single-binary worker embedding entrypoints (for in-tree CMake consumers
 * linking Capsid::capsid_worker_core alongside Capsid::runtime).
 *
 * Place at the top of the host executable's main():
 *
 *   if (capsid_is_worker_cli(argc, argv)) {
 *       return capsid_worker_cli_main(argc, argv);
 *   }
 *
 * Point capsid_worker_config.worker_path at the host executable itself so the
 * spawned child enters the isolated OS strict sandbox without shipping a
 * separate capsid-worker binary on disk.
 */
int capsid_is_worker_cli(int argc, char** argv);
int capsid_worker_cli_main(int argc, char** argv);

#ifdef __cplusplus
}
#endif

#endif
