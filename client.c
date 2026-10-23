// Preserve one interface for the TUI/console while changing where work lives.
// Local clients own a downloader; remote clients own only a service address and cursor.
#include "client.h"
#include "file.h"
#include "service.h"
#include <stdlib.h>
#include <string.h>
struct blitz_client {
    downloader_t *local;
    char *directory;
    char *local_directory;
    char *override;
    int supports_pause;
    int supports_cancel;
    uint64_t cursor;
};
static int standalone;
void client_set_standalone(int value) { standalone = value; }
int client_is_remote(const blitz_client_t *c) { return c && c->directory; }
int client_supports_pause(const blitz_client_t *c) { return c && (c->local || c->supports_pause); }
int client_supports_cancel(const blitz_client_t *c) { return c && (c->local || c->supports_cancel); }
const char *client_data_directory(const blitz_client_t *c) { return c->directory ? c->directory : c->local_directory; }
static int fail(downloader_error_t *e, const char *s) {
    if (e)
        snprintf(e->message, sizeof(e->message), "%s", s);
    return -1;
}
static int greeting(blitz_client_t *c, downloader_error_t *e) {
    cJSON *j = blitz_request("hello"), *r = blitz_rpc(c->directory, j, e);
    cJSON_Delete(j);
    if (!r)
        return -1;
    int rc = bj_read_u64(r, "notice_cursor", &c->cursor);
    c->supports_pause = 0;
    c->supports_cancel = 0;
    const cJSON *operation;
    cJSON_ArrayForEach(operation, cJSON_GetObjectItemCaseSensitive(r, "operations")) {
        if (cJSON_IsString(operation) && !strcmp(operation->valuestring, "toggle_pause"))
            c->supports_pause = 1;
        if (cJSON_IsString(operation) && !strcmp(operation->valuestring, "cancel")) c->supports_cancel = 1;
    }
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service greeting.") : 0;
}
int client_open_with_services(const downloader_config_t *cfg, const downloader_services_t *services,
                              blitz_client_t **out, downloader_error_t *e) {
    blitz_client_t *c = calloc(1, sizeof(*c));
    if (!c)
        return fail(e, "Unable to allocate client.");
    if (downloader_open_with_services(cfg, services, &c->local, e)) {
        free(c);
        return -1;
    }
    c->local_directory = ipc_data_directory(cfg, e);
    if (!c->local_directory) {
        downloader_close(c->local, NULL);
        free(c);
        return -1;
    }
    *out = c;
    return 0;
}
int client_open(const downloader_config_t *cfg, blitz_client_t **out, downloader_error_t *e) {
    if (standalone)
        return client_open_with_services(cfg, NULL, out, e);
    blitz_client_t *c = calloc(1, sizeof(*c));
    if (!c)
        return fail(e, "Unable to allocate client.");
    downloader_config_t defaults = {0};
    if (!cfg)
        cfg = &defaults;
    char *exe = ipc_executable();
    c->directory = blitz_service_connect(cfg, exe, 1, e);
    free(exe);
    if (!c->directory) {
        free(c);
        return -1;
    }
    settings_t settings = {0};
    if (greeting(c, e) || client_get_settings(c, &settings, &c->override, e)) {
        settings_clear(&settings);
        free(c->override);
        free(c->directory);
        free(c);
        return -1;
    }
    settings_clear(&settings);
    *out = c;
    return 0;
}
// Detaching a remote client must not issue a stop RPC: browsers and other
// terminals may still depend on the same service.
int client_close(blitz_client_t *c, downloader_error_t *e) {
    if (!c)
        return 0;
    int rc = c->local ? downloader_close(c->local, e) : 0;
    free(c->directory);
    free(c->local_directory);
    free(c->override);
    free(c);
    return rc;
}
int client_restart_service(blitz_client_t *c, downloader_error_t *e) {
    if (!client_is_remote(c))
        return fail(e, "Standalone mode has no background service to restart.");
    char *exe = ipc_executable();
    if (!exe)
        return fail(e, "Unable to locate the current Blitz executable.");
    downloader_config_t cfg = {0};
    cfg.data_directory = c->directory;
    cfg.downloads_directory = c->override && *c->override ? c->override : NULL;
    char *dir = blitz_service_restart(&cfg, exe, e);
    free(exe);
    if (!dir)
        return -1;
    free(c->directory);
    c->directory = dir;
    if (greeting(c, e))
        return -1;
    return c->supports_pause && c->supports_cancel ? 0 : fail(e, "Replacement service still lacks current download controls. Check the executable path.");
}
static cJSON *call(blitz_client_t *c, cJSON *j, downloader_error_t *e) {
    cJSON *r = blitz_rpc(c->directory, j, e);
    cJSON_Delete(j);
    return r;
}
static int simple(blitz_client_t *c, const char *op, downloader_error_t *e) {
    cJSON *r = call(c, blitz_request(op), e);
    if (!r)
        return -1;
    cJSON_Delete(r);
    return 0;
}
#define SIMPLE(name, op)                                                                                     \
    int client_##name(blitz_client_t *c, downloader_error_t *e) {                                            \
        if (c->local)                                                                                        \
            return downloader_##name(c->local, e);                                                           \
        return simple(c, op, e);                                                                             \
    }
SIMPLE(start_queue, "start")
SIMPLE(enable_on_complete_action, "enable_action")
SIMPLE(disable_on_complete_action, "disable_action")
int client_history(blitz_client_t *c, downloader_snapshot_t *s, downloader_error_t *e) {
    if (c->local)
        return downloader_history(c->local, s, e);
    cJSON *r = call(c, blitz_request("history"), e);
    if (!r)
        return -1;
    int rc = bj_read_snapshot(cJSON_GetObjectItemCaseSensitive(r, "snapshot"), s);
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service snapshot.") : 0;
}
int client_get_settings(blitz_client_t *c, settings_t *s, char **override, downloader_error_t *e) {
    if (c->local)
        return downloader_get_settings(c->local, s, override, e);
    cJSON *r = call(c, blitz_request("settings"), e);
    if (!r)
        return -1;
    const char *dir = bj_string(r, "override");
    int rc = dir ? bj_read_settings(cJSON_GetObjectItemCaseSensitive(r, "settings"), s) : -1;
    *override = !rc ? file_string_copy(dir) : NULL;
    if (!*override) {
        settings_clear(s);
        rc = -1;
    }
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service settings.") : 0;
}
int client_update_settings(blitz_client_t *c, const settings_t *s, downloader_error_t *e) {
    if (c->local)
        return downloader_update_settings(c->local, s, e);
    cJSON *j = blitz_request("set_settings");
    cJSON_AddItemToObject(j, "settings", bj_settings(s));
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    cJSON_Delete(r);
    return 0;
}
int client_add(blitz_client_t *c, const char *url, uint64_t *id, downloader_error_t *e) {
    if (c->local)
        return start_download(c->local, url, id, e);
    cJSON *j = blitz_request("add");
    cJSON_AddStringToObject(j, "url", url);
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    int rc = bj_read_u64(r, "job_id", id);
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service job ID.") : 0;
}
int client_resume(blitz_client_t *c, uint64_t id, downloader_error_t *e) {
    if (c->local)
        return resume_download(c->local, id, e);
    cJSON *j = blitz_request("resume");
    bj_u64(j, "job_id", id);
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    cJSON_Delete(r);
    return 0;
}
int client_toggle_pause(blitz_client_t *c, uint64_t id, int *paused, downloader_error_t *e) {
    if (!paused)
        return fail(e, "A pause output is required.");
    if (c->local)
        return downloader_toggle_pause(c->local, id, paused, e);
    if (!c->supports_pause)
        return fail(e, "This background service needs updating. Choose Restart service to enable Space pause / resume.");
    cJSON *j = blitz_request("toggle_pause");
    bj_u64(j, "job_id", id);
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(r, "paused");
    int valid = cJSON_IsBool(value);
    if (valid)
        *paused = cJSON_IsTrue(value);
    cJSON_Delete(r);
    return valid ? 0 : fail(e, "Invalid service pause state.");
}

int client_cancel(blitz_client_t *c, uint64_t id, downloader_error_t *e) {
    if (c->local) return downloader_cancel(c->local, id, e);
    if (!c->supports_cancel) return fail(e, "This background service needs updating. Choose Restart service to enable download cancellation.");
    cJSON *j = blitz_request("cancel");
    bj_u64(j, "job_id", id);
    cJSON *r = call(c, j, e);
    if (!r) return -1;
    cJSON_Delete(r);
    return 0;
}

int client_resolve_issue(blitz_client_t *c, const downloader_recovery_request_t *v, downloader_error_t *e) {
    if (c->local)
        return downloader_resolve_issue(c->local, v, e);
    cJSON *j = blitz_request("resolve");
    bj_u64(j, "job_id", v->id);
    bj_u64(j, "revision", v->issue_revision);
    bj_u64(j, "choice", v->choice);
    if (v->replacement_url)
        cJSON_AddStringToObject(j, "replacement_url", v->replacement_url);
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    cJSON_Delete(r);
    return 0;
}
int client_clear_completed(blitz_client_t *c, size_t *cleared, downloader_error_t *e) {
    if (c->local)
        return downloader_clear_completed(c->local, cleared, e);
    cJSON *r = call(c, blitz_request("clear"), e);
    if (!r)
        return -1;
    uint64_t n;
    int rc = bj_read_u64(r, "cleared", &n);
    if (!rc && cleared)
        *cleared = (size_t)n;
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service result.") : 0;
}
// A remote cursor advances only after a complete reply is decoded. Other
// terminals keep their own cursors and therefore see the same underlying notices.
int client_next_notice(blitz_client_t *c, downloader_notice_t *n, downloader_error_t *e) {
    if (c->local)
        return downloader_next_notice(c->local, n, e);
    cJSON *j = blitz_request("notice");
    bj_u64(j, "cursor", c->cursor);
    cJSON *r = call(c, j, e);
    if (!r)
        return -1;
    uint64_t cursor, u;
    int rc = bj_read_u64(r, "cursor", &cursor);
    int available = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "available"));
    if (!rc && available) {
        const char *text = bj_string(r, "message");
        if (!text)
            rc = -1;
        else
            snprintf(n->message, sizeof(n->message), "%s", text);
        if (bj_read_u64(r, "kind", &u))
            rc = -1;
        else
            n->kind = (downloader_notice_kind_t)u;
        if (bj_read_u64(r, "action", &u))
            rc = -1;
        else
            n->action = (completion_action_t)u;
        if (bj_read_u64(r, "job_id", &n->id))
            rc = -1;
    }
    if (!rc)
        c->cursor = cursor;
    cJSON_Delete(r);
    return rc ? fail(e, "Invalid service notice.") : available;
}
