#ifndef BLITZ_CLIENT_H
#define BLITZ_CLIENT_H
#include "downloader.h"
// This facade owns either a local core context or a remote connection address.
// Returned settings/snapshots keep the ownership rules of downloader.h.
typedef struct blitz_client blitz_client_t;
void client_set_standalone(int standalone);
int client_is_remote(const blitz_client_t *client);
int client_supports_pause(const blitz_client_t *client);
int client_supports_cancel(const blitz_client_t *client);
const char *client_data_directory(const blitz_client_t *client);
int client_restart_service(blitz_client_t *client, downloader_error_t *error);
int client_open(const downloader_config_t *config, blitz_client_t **client, downloader_error_t *error);
int client_open_with_services(const downloader_config_t *config, const downloader_services_t *services,
                              blitz_client_t **client, downloader_error_t *error);
int client_close(blitz_client_t *client, downloader_error_t *error);
int client_get_settings(blitz_client_t *, settings_t *, char **, downloader_error_t *);
int client_update_settings(blitz_client_t *, const settings_t *, downloader_error_t *);
int client_enable_on_complete_action(blitz_client_t *, downloader_error_t *);
int client_disable_on_complete_action(blitz_client_t *, downloader_error_t *);
int client_next_notice(blitz_client_t *, downloader_notice_t *, downloader_error_t *);
int client_add(blitz_client_t *, const char *, uint64_t *, downloader_error_t *);
int client_resume(blitz_client_t *, uint64_t, downloader_error_t *);
int client_toggle_pause(blitz_client_t *, uint64_t, int *, downloader_error_t *);
int client_cancel(blitz_client_t *, uint64_t, downloader_error_t *);
int client_resolve_issue(blitz_client_t *, const downloader_recovery_request_t *, downloader_error_t *);
int client_start_queue(blitz_client_t *, downloader_error_t *);
int client_clear_completed(blitz_client_t *, size_t *, downloader_error_t *);
int client_history(blitz_client_t *, downloader_snapshot_t *, downloader_error_t *);
#endif
