#ifndef BLITZ_SERVICE_H
#define BLITZ_SERVICE_H
#include "bridge_json.h"
#include "ipc.h"
int blitz_service_run(const downloader_config_t *config, downloader_error_t *error);
// Opens/starts a service without acquiring its history in the client process.
char *blitz_service_connect(const downloader_config_t *config, const char *executable, int start,
                            downloader_error_t *error);
// Requests remain caller-owned; successful replies are owned by the caller.
// A NULL reply does not prove that a mutating request was rejected.
cJSON *blitz_rpc(const char *directory, cJSON *request, downloader_error_t *error);
cJSON *blitz_request(const char *operation);
int blitz_service_stop(const downloader_config_t *config, downloader_error_t *error);
char *blitz_service_restart(const downloader_config_t *config, const char *executable, downloader_error_t *error);
#endif
