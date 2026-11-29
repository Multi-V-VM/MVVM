/*
 * WASI preview1 + wasix_32v1 host interface for MVVM's WAMR runtime.
 *
 * WASI file descriptors are host file descriptors and WASI paths are host
 * paths: the only preopen is fd 3 = "/" (opened by the runner), so a guest
 * linked against wasix-libc sees the host file system, sockets and terminal
 * directly. Threads use wasi-threads (shared memory); signals are delivered
 * on the guest's main thread through the export registered with
 * wasix_32v1.callback_signal.
 */
#ifndef MVVM_WASIX_SHIM_H
#define MVVM_WASIX_SHIM_H

#include <signal.h>
#include <stdbool.h>

#include "wasm_export.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WASIX_PREOPEN_FD 3

/* argv/envp must stay valid for the life of the process. */
void wasix_shim_set_args(int argc, char **argv, char **envp);

/* Registers wasi_snapshot_preview1, wasix_32v1 and the wasi.thread-spawn
 * wrapper. Call after wasm_runtime_full_init and before loading modules. */
bool wasix_shim_register(void);

/* The signals the shim catches and forwards to the guest. */
void wasix_shim_handled_signals(sigset_t *set);

/* Installs the host signal handlers. Call on the process's first thread
 * with the handled signals blocked; only the guest main thread unblocks
 * them. */
void wasix_shim_install_signal_handlers(void);

/* Marks the calling thread as the guest's main thread. */
void wasix_shim_set_main(wasm_module_inst_t inst);

/* Puts the terminal back the way tty_set found it. */
void wasix_shim_restore_tty(void);

#ifdef __cplusplus
}
#endif

#endif
