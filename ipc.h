#ifndef BLITZ_IPC_H
#define BLITZ_IPC_H
#include <stddef.h>
#include <stdint.h>
#include "downloader.h"
#ifdef _WIN32
#include <windows.h>
typedef HANDLE ipc_handle_t;
#define IPC_INVALID INVALID_HANDLE_VALUE
#else
typedef int ipc_handle_t;
#define IPC_INVALID (-1)
#endif
#define IPC_FRAME_LIMIT (16u * 1024u * 1024u)
typedef struct ipc_listener ipc_listener_t;
// Returned paths and receive buffers belong to the caller. Handles/listeners
// must be closed explicitly; closing a client handle never stops the service.
char *ipc_data_directory(const downloader_config_t *config, downloader_error_t *error);
char *ipc_executable(void);
int ipc_same_directory(const char *first, const char *second);
int ipc_main(int (*run)(int, char **), int argc, char **argv);
int ipc_redirect_log(const downloader_config_t *config, downloader_error_t *error);
// Background mode detaches with no inherited terminal. Foreground mode
// hands off to the helper. Windows opens a console for interactive review.
int ipc_launch(const char *const *args, int background, downloader_error_t *error);
int ipc_spawn_service(const char *executable, const downloader_config_t *config, downloader_error_t *error);
ipc_handle_t ipc_connect(const char *directory, downloader_error_t *error);
int ipc_listen(const char *directory, ipc_listener_t **listener, downloader_error_t *error);
ipc_handle_t ipc_accept(ipc_listener_t *listener); // 200ms polling, invalid on timeout.
void ipc_listener_close(ipc_listener_t *listener);
void ipc_close(ipc_handle_t handle);
int ipc_send(ipc_handle_t handle, const char *text, size_t size);
char *ipc_receive(ipc_handle_t handle, size_t *size);
void ipc_sleep(unsigned milliseconds);
#endif
