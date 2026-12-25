#ifndef WORKERLET_WORKER_RUNTIME_H
#define WORKERLET_WORKER_RUNTIME_H

#include <cstdint>

int workerlet_run_worker(int ipc_fd, int network_namespace_fd);
struct WorkerCoreIo;
int workerlet_run_worker(int ipc_fd, int network_namespace_fd, const WorkerCoreIo* io);
int workerlet_run_worker(int ipc_fd, int network_namespace_fd, std::int64_t borrowed_source_handle,
                         std::uint64_t borrowed_source_size, const WorkerCoreIo* io);
int workerlet_run_worker(int ipc_fd, int network_namespace_fd, std::int64_t borrowed_source_handle,
                         std::uint64_t borrowed_source_size, std::int64_t tls_ca_handle,
                         const WorkerCoreIo* io);
// Shared launch path; only a test embedding supplies a custom I/O strategy.
int workerlet_worker_main(int argc, char** argv, const WorkerCoreIo* io);

#endif
