// A legacy peer omits capabilities and refuses one shutdown. Replacement then
// starts this same executable in service mode, exercising the real client IPC.
#include "client.h"
#include "file.h"
#include "service.h"
#include "thread.h"
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #x, error.message); abort(); } } while (0)
typedef struct { ipc_listener_t *listener; const char *downloads; int stops, pause_requests; } legacy_t;
static void legacy_service(void *arg) {
    legacy_t *legacy = arg;
    int stopping = 0;
    while (!stopping) {
        ipc_handle_t h = ipc_accept(legacy->listener);
        if (h == IPC_INVALID) continue;
        size_t size = 0;
        char *bytes = ipc_receive(h, &size);
        cJSON *request = bytes ? bj_parse(bytes, size) : NULL;
        free(bytes);
        const char *op = bj_string(request, "op");
        if (op) {
            cJSON *reply = cJSON_CreateObject();
            int ok = 1;
            if (!strcmp(op, "hello")) bj_u64(reply, "notice_cursor", 0);
            else if (!strcmp(op, "settings")) {
                settings_t settings = {0}; settings_defaults(&settings, NULL);
                cJSON_AddItemToObject(reply, "settings", bj_settings(&settings));
                cJSON_AddStringToObject(reply, "override", legacy->downloads); settings_clear(&settings);
            } else if (!strcmp(op, "stop")) {
                if (!legacy->stops++) { ok = 0; cJSON_AddStringToObject(reply, "error", "Checkpoint failure. Service remains running."); }
                else stopping = 1;
            } else {
                if (!strcmp(op, "toggle_pause")) legacy->pause_requests++;
                ok = 0; cJSON_AddStringToObject(reply, "error", "Unsupported service operation.");
            }
            cJSON_AddNumberToObject(reply, "version", BRIDGE_VERSION); cJSON_AddBoolToObject(reply, "ok", ok);
            char *text = cJSON_PrintUnformatted(reply);
            ipc_send(h, text, strlen(text)); free(text); cJSON_Delete(reply);
        }
        cJSON_Delete(request); ipc_close(h);
    }
    ipc_listener_close(legacy->listener);
}
static int run(int argc, char **argv) {
    downloader_error_t error = {0};
    downloader_config_t cfg = {0};
    if (argc > 1 && !strcmp(argv[1], "--service")) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--data-dir") && i + 1 < argc) cfg.data_directory = argv[++i];
            else if (!strcmp(argv[i], "--downloads-dir") && i + 1 < argc) cfg.downloads_directory = argv[++i];
        }
        return ipc_redirect_log(&cfg, &error) || blitz_service_run(&cfg, &error) ? 1 : 0;
    }
    CHECK(argc == 2);
    if (file_exists(argv[1], NULL) == 1) CHECK(!file_remove_tree(argv[1], NULL));
    cfg.data_directory = argv[1];
    char *dir = ipc_data_directory(&cfg, &error);
    CHECK(dir);
    char *downloads = file_join(dir, "downloads with spaces");
    cfg.downloads_directory = downloads;
    legacy_t legacy = {.downloads=downloads};
    CHECK(!ipc_listen(dir, &legacy.listener, &error));
    thread_pool_t *worker = thread_pool_create(1);
    CHECK(worker && !thread_pool_submit(worker, legacy_service, &legacy));
    blitz_client_t *client = NULL;
    CHECK(!client_open(&cfg, &client, &error));
    CHECK(client_is_remote(client) && !client_supports_pause(client));
    CHECK(!client_supports_cancel(client));
    CHECK(client_cancel(client, 1, &error) == -1 && strstr(error.message, "Restart service"));
    int paused = 0;
    CHECK(client_toggle_pause(client, 1, &paused, &error) == -1 && strstr(error.message, "Restart service"));
    CHECK(client_restart_service(client, &error) == -1 && strstr(error.message, "Checkpoint failure"));
    CHECK(!client_restart_service(client, &error));
    thread_pool_destroy(worker);
    CHECK(!legacy.pause_requests && legacy.stops == 2 && client_supports_pause(client));
    CHECK(client_supports_cancel(client));
    settings_t settings = {0}; char *override = NULL;
    CHECK(!client_get_settings(client, &settings, &override, &error));
    CHECK(!strcmp(override, downloads));
    settings_clear(&settings); free(override);
    uint64_t id;
    CHECK(!client_add(client, "https://example.invalid/queued.zip", &id, &error));
    CHECK(!client_toggle_pause(client, id, &paused, &error) && paused);
    CHECK(!client_restart_service(client, &error));
    downloader_snapshot_t history = {0};
    CHECK(!client_history(client, &history, &error));
    CHECK(history.count == 1 && history.records[0].id == id && history.records[0].status == DB_PAUSED);
    CHECK(!history.queue_running && !history.active);
    downloader_snapshot_clear(&history);
    CHECK(client_toggle_pause(client, 0, &paused, &error) == -1);
    CHECK(!client_cancel(client, id, &error));
    CHECK(!client_cancel(client, id, &error));
    CHECK(client_cancel(client, 0, &error) == -1);
    CHECK(!client_restart_service(client, &error));
    CHECK(!client_history(client, &history, &error));
    CHECK(history.count == 1 && history.records[0].status == DB_CANCELED && !history.active);
    downloader_snapshot_clear(&history);
    CHECK(!client_resume(client, id, &error));
    CHECK(!client_cancel(client, id, &error));
    CHECK(!client_close(client, &error));
    CHECK(!blitz_service_stop(&cfg, &error));
    free(dir); free(downloads);
    puts("Legacy service detection, failed shutdown, graceful replacement, and paused history passed.");
    return 0;
}
int main(int argc, char **argv) { return ipc_main(run, argc, argv); }
