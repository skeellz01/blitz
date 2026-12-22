// Connection workers translate RPCs into the downloader API. The core scheduler
// still serializes durable state; the service mutex protects notices and shutdown state.
#include "service.h"
#include "file.h"
#include "thread.h"
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#endif

#define NOTICE_CAPACITY 512
static int fail(downloader_error_t *e, const char *s) {
    if (e)
        snprintf(e->message, sizeof(e->message), "%s", s);
    return -1;
}
cJSON *blitz_request(const char *operation) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "version", BRIDGE_VERSION);
    cJSON_AddStringToObject(j, "op", operation);
    return j;
}
// A failed reply can follow a successful mutation. Leave retries to callers
// that can reconcile ownership tokens instead of blindly submitting the operation twice.
cJSON *blitz_rpc(const char *directory, cJSON *request, downloader_error_t *e) {
    char *text = cJSON_PrintUnformatted(request);
    if (!text) {
        fail(e, "Unable to encode service request.");
        return NULL;
    }
    ipc_handle_t h = ipc_connect(directory, e);
    cJSON *response = NULL;
    if (h != IPC_INVALID) {
        if (!ipc_send(h, text, strlen(text))) {
            size_t n = 0;
            char *reply = ipc_receive(h, &n);
            if (reply) {
                response = bj_parse(reply, n);
                free(reply);
            }
        }
        ipc_close(h);
    }
    free(text);
    if (!response) {
        fail(e, "Blitz service connection failed; request outcome may be unknown.");
        return NULL;
    }
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(response, "version");
    if (!cJSON_IsNumber(version) || version->valuedouble != BRIDGE_VERSION ||
        !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(response, "ok"))) {
        const char *message = bj_string(response, "error");
        fail(e, message ? message : "Incompatible service response.");
        cJSON_Delete(response);
        return NULL;
    }
    return response;
}
// Startup and lifetime use different locks: serialize launchers here, while
// the child service holds its lifetime/history locks after becoming the owner.
char *blitz_service_connect(const downloader_config_t *cfg, const char *exe, int start,
                            downloader_error_t *e) {
    char *dir = ipc_data_directory(cfg, e);
    if (!dir)
        return NULL;
    ipc_handle_t h = ipc_connect(dir, NULL);
    if (h == IPC_INVALID && start) {
        file_error_t f = {0};
        char *lockpath = file_join(dir, "service-start.lock");
        file_lock_t *lock = NULL;
        uint64_t deadline = actions_monotonic_ms() + 10000;
        while (h == IPC_INVALID && actions_monotonic_ms() < deadline) {
            if (lockpath && file_lock_open(lockpath, &lock, &f) == 0) {
                h = ipc_connect(dir, NULL);
                if (h == IPC_INVALID) {
                    downloader_config_t config = *cfg;
                    config.data_directory = dir;
                    if (!exe || ipc_spawn_service(exe, &config, e))
                        break;
                    while (actions_monotonic_ms() < deadline && (h = ipc_connect(dir, NULL)) == IPC_INVALID)
                        ipc_sleep(50);
                }
                break;
            }
            ipc_sleep(50);
            h = ipc_connect(dir, NULL);
        }
        file_lock_close(lock);
        free(lockpath);
    }
    if (h == IPC_INVALID) {
        free(dir);
        fail(e, "Blitz service unavailable. Check its log, binary path, or a running standalone session.");
        return NULL;
    }
    ipc_close(h);
    cJSON *request = blitz_request("hello");
    if (cfg && cfg->downloads_directory) {
        char *absolute = file_absolute(cfg->downloads_directory);
        if (!absolute) {
            cJSON_Delete(request);
            free(dir);
            fail(e, "Unable to resolve download directory.");
            return NULL;
        }
        cJSON_AddStringToObject(request, "downloads_directory", absolute);
        free(absolute);
    }
    cJSON *reply = blitz_rpc(dir, request, e);
    cJSON_Delete(request);
    if (!reply) {
        free(dir);
        return NULL;
    }
    cJSON_Delete(reply);
    return dir;
}

typedef struct {
    downloader_t *downloader;
    thread_sync_t *sync;
    int stopping;
    uint64_t sequence;
    downloader_notice_t notices[NOTICE_CAPACITY];
} service_t;
typedef struct {
    service_t *service;
    ipc_handle_t handle;
} connection_t;
static int stopping(service_t *s) {
    thread_sync_lock(s->sync);
    int v = s->stopping;
    thread_sync_unlock(s->sync);
    return v;
}
// The downloader notice API consumes events. Fan them into a bounded ring so
// independent terminal cursors do not steal notifications from one another.
static void collect_notices(service_t *s) {
    thread_sync_lock(s->sync);
    downloader_notice_t n;
    while (downloader_next_notice(s->downloader, &n, NULL) == 1) {
        s->notices[s->sequence % NOTICE_CAPACITY] = n;
        s->sequence++;
    }
    thread_sync_unlock(s->sync);
}
static void browser_result(cJSON *out, const downloader_browser_result_t *r) {
    static const char *states[] = {"ordinary", "prepared", "committed", "aborted"};
    bj_u64(out, "job_id", r->id);
    cJSON_AddStringToObject(out, "handoff", states[r->handoff]);
    cJSON_AddStringToObject(out, "status", db_status_name(r->status));
    cJSON_AddStringToObject(out, "transfer_error", r->error);
}
// Keep full history (including signed URLs and local paths) inside Blitz.
// Send active samples even on history pages so the header stays live.
static int browser_queue(downloader_t *d, const cJSON *j, cJSON *out, downloader_error_t *e) {
    const char *view = bj_string(j, "view");
    uint64_t offset = 0;
    if (!view || (strcmp(view, "active") && strcmp(view, "completed") && strcmp(view, "all")) ||
        bj_read_u64(j, "offset", &offset))
        return fail(e, "Invalid queue page.");
    downloader_snapshot_t snap = {0};
    if (downloader_history(d, &snap, e)) return -1;
    cJSON *jobs = cJSON_AddArrayToObject(out, "jobs");
    cJSON *samples = cJSON_AddArrayToObject(out, "samples");
    const char *phases[] = {"Checking", "Downloading", "Assembling", "Publishing"};
    for (size_t i = 0; i < snap.progress_count; i++) {
        const downloader_progress_t *p = &snap.progress[i];
        cJSON *sample = cJSON_CreateObject();
        cJSON_AddItemToArray(samples, sample);
        bj_u64(sample, "id", p->id);
        bj_u64(sample, "attempt", p->attempt);
        bj_u64(sample, "ms", p->sample_ms);
        bj_i64(sample, "received", p->received_bytes);
        bj_i64(sample, "live", p->live_bytes);
        cJSON_AddStringToObject(sample, "phase", phases[p->phase]);
        cJSON_AddBoolToObject(sample, "pausing", p->pause_requested);
        cJSON_AddBoolToObject(sample, "canceling", p->cancel_requested);
    }
    size_t count = 0;
    // Running first, then newest waiting jobs, then history.
    for (int group = 0; group < 3; group++) {
        for (size_t i = snap.count; i > 0; i--) {
            const db_record_t *r = &snap.records[i - 1];
            if (r->browser_handoff == DB_BROWSER_PREPARED || r->browser_handoff == DB_BROWSER_ABORTED) continue;
            int rank = r->status == DB_ONGOING ? 0 : (r->status == DB_QUEUED || r->status == DB_PAUSED) ? 1 : 2;
            for (size_t k = 0; k < snap.progress_count; k++)
                if (snap.progress[k].id == r->id) rank = 0;
            if (rank != group || (!strcmp(view, "active") && rank == 2) ||
                (!strcmp(view, "completed") && r->status != DB_COMPLETED)) continue;
            if (count++ < offset || count - offset > 30) continue;
            const char *name = r->destination;
            for (const char *c = name; *c; c++)
                if (*c == '/' || *c == '\\') name = c + 1;
            cJSON *row = cJSON_CreateObject();
            cJSON_AddItemToArray(jobs, row);
            bj_u64(row, "id", r->id);
            cJSON_AddStringToObject(row, "name", *name ? name : "Download");
            cJSON_AddStringToObject(row, "status", db_status_name(r->status));
            bj_i64(row, "total", r->total_size);
            bj_i64(row, "saved", r->completed_bytes);
        }
    }
    bj_u64(out, "count", count);
    downloader_snapshot_clear(&snap);
    return 0;
}

static int process(service_t *s, const cJSON *j, cJSON *out, downloader_error_t *e) {
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(j, "version");
    const char *op = bj_string(j, "op");
    if (!cJSON_IsObject(j) || !cJSON_IsNumber(version) || version->valuedouble != BRIDGE_VERSION || !op)
        return fail(e, "Expected a version 1 protocol request.");
    if (stopping(s))
        return fail(e, "Blitz service is stopping.");
    downloader_t *d = s->downloader;
    if (!strcmp(op, "hello") || !strcmp(op, "ping")) {
        const char *dir = bj_string(j, "downloads_directory");
        settings_t settings = {0};
        char *override = NULL;
        int rc = downloader_get_settings(d, &settings, &override, e);
        if (!rc && dir && !ipc_same_directory(dir, *override ? override : settings.download_directory))
            rc = fail(e, "Download directory override conflicts with the running service. Stop it before "
                         "changing the override.");
        settings_clear(&settings);
        free(override);
        thread_sync_lock(s->sync);
        bj_u64(out, "notice_cursor", s->sequence);
        thread_sync_unlock(s->sync);
        const char *operations[] = {"toggle_pause", "clear", "cancel"};
        cJSON_AddItemToObject(out, "operations", cJSON_CreateStringArray(operations, 3));
        return rc;
    }
    if (!strcmp(op, "prepare") || !strcmp(op, "commit") || !strcmp(op, "abort") || !strcmp(op, "lookup")) {
        const char *token = bj_string(j, "request_id");
        downloader_browser_result_t r = {0};
        int rc;
        if (!strcmp(op, "prepare"))
            rc = downloader_browser_prepare(d, bj_string(j, "url"), token, &r, e);
        else if (!strcmp(op, "commit"))
            rc = downloader_browser_commit(d, token, &r, e);
        else if (!strcmp(op, "abort"))
            rc = downloader_browser_abort(d, token, &r, e);
        else
            rc = downloader_browser_lookup(d, token, &r, e);
        if (rc == 1) {
            cJSON_AddBoolToObject(out, "found", 0);
            return 0;
        }
        if (!rc) {
            cJSON_AddBoolToObject(out, "found", 1);
            browser_result(out, &r);
        }
        return rc;
    }
    if (!strcmp(op, "browser_queue")) return browser_queue(d, j, out, e);
    if (!strcmp(op, "browser_pause") || !strcmp(op, "browser_resume") || !strcmp(op, "browser_cancel")) {
        uint64_t id;
        if (bj_read_u64(j, "job_id", &id) || !id) return fail(e, "Invalid job ID.");
        if (!strcmp(op, "browser_cancel")) return downloader_cancel(d, id, e);
        return downloader_set_paused(d, id, !strcmp(op, "browser_pause"), e);
    }
    if (!strcmp(op, "history")) {
        downloader_snapshot_t snapshot = {0};
        int rc = downloader_history(d, &snapshot, e);
        if (!rc)
            cJSON_AddItemToObject(out, "snapshot", bj_snapshot(&snapshot));
        downloader_snapshot_clear(&snapshot);
        return rc;
    }
    if (!strcmp(op, "settings")) {
        settings_t settings = {0};
        char *override = NULL;
        int rc = downloader_get_settings(d, &settings, &override, e);
        if (!rc) {
            cJSON_AddItemToObject(out, "settings", bj_settings(&settings));
            cJSON_AddStringToObject(out, "override", override);
        }
        settings_clear(&settings);
        free(override);
        return rc;
    }
    if (!strcmp(op, "set_settings")) {
        settings_t settings = {0};
        if (bj_read_settings(cJSON_GetObjectItemCaseSensitive(j, "settings"), &settings))
            return fail(e, "Invalid settings.");
        int rc = downloader_update_settings(d, &settings, e);
        settings_clear(&settings);
        return rc;
    }
    if (!strcmp(op, "add")) {
        uint64_t id;
        int rc = start_download(d, bj_string(j, "url"), &id, e);
        if (!rc)
            bj_u64(out, "job_id", id);
        return rc;
    }
    if (!strcmp(op, "start"))
        return downloader_start_queue(d, e);
    if (!strcmp(op, "enable_action"))
        return downloader_enable_on_complete_action(d, e);
    if (!strcmp(op, "disable_action"))
        return downloader_disable_on_complete_action(d, e);
    if (!strcmp(op, "clear")) {
        size_t count = 0;
        int rc = downloader_clear_completed(d, &count, e);
        if (!rc)
            bj_u64(out, "cleared", count);
        return rc;
    }
    if (!strcmp(op, "cancel")) {
        uint64_t id;
        if (bj_read_u64(j, "job_id", &id) || !id) return fail(e, "Invalid job ID.");
        return downloader_cancel(d, id, e);
    }
    if (!strcmp(op, "toggle_pause")) {
        uint64_t id;
        if (bj_read_u64(j, "job_id", &id) || !id)
            return fail(e, "Invalid job ID.");
        int paused = 0;
        int rc = downloader_toggle_pause(d, id, &paused, e);
        if (!rc)
            cJSON_AddBoolToObject(out, "paused", paused);
        return rc;
    }
    if (!strcmp(op, "resume") || !strcmp(op, "resolve")) {
        uint64_t id;
        if (bj_read_u64(j, "job_id", &id) || !id)
            return fail(e, "Invalid job ID.");
        if (!strcmp(op, "resume"))
            return resume_download(d, id, e);
        uint64_t revision, choice;
        if (bj_read_u64(j, "revision", &revision) || bj_read_u64(j, "choice", &choice) ||
            choice > DOWNLOAD_RECOVERY_CANCEL)
            return fail(e, "Invalid recovery request.");
        downloader_recovery_request_t r = {id, revision, (downloader_recovery_t)choice,
                                           bj_string(j, "replacement_url")};
        return downloader_resolve_issue(d, &r, e);
    }
    // Cursors are sequence numbers, not ring indexes. Clamp a stale cursor to
    // retained history and signal overflow instead of reading overwritten events.
    if (!strcmp(op, "notice")) {
        uint64_t cursor;
        if (bj_read_u64(j, "cursor", &cursor))
            return fail(e, "Invalid notice cursor.");
        collect_notices(s);
        thread_sync_lock(s->sync);
        if (cursor > s->sequence)
            cursor = s->sequence;
        if (s->sequence - cursor > NOTICE_CAPACITY) {
            cursor = s->sequence - NOTICE_CAPACITY;
            cJSON_AddBoolToObject(out, "notices_lost", 1);
        }
        int available = cursor < s->sequence;
        cJSON_AddBoolToObject(out, "available", available);
        if (available) {
            downloader_notice_t *n = &s->notices[cursor % NOTICE_CAPACITY];
            bj_u64(out, "kind", n->kind);
            bj_u64(out, "job_id", n->id);
            bj_u64(out, "action", n->action);
            cJSON_AddStringToObject(out, "message", n->message);
            cursor++;
        }
        bj_u64(out, "cursor", cursor);
        thread_sync_unlock(s->sync);
        return 0;
    }
    if (!strcmp(op, "stop")) {
        thread_sync_lock(s->sync);
        s->stopping = 1;
        thread_sync_unlock(s->sync);
        return 0;
    }
    return fail(e, "Unsupported service operation.");
}
// One connection carries one request/reply; connections do not own downloader
// lifetime. Wait for these workers before closing the shared core context.
static void serve(void *argument) {
    connection_t *c = argument;
    size_t size = 0;
    char *text = ipc_receive(c->handle, &size);
    cJSON *request = text ? bj_parse(text, size) : NULL, *out = cJSON_CreateObject();
    free(text);
    downloader_error_t error = {0};
    int rc = request ? process(c->service, request, out, &error)
                     : fail(&error, "Malformed or oversized protocol request.");
    cJSON_AddNumberToObject(out, "version", BRIDGE_VERSION);
    cJSON_AddBoolToObject(out, "ok", rc == 0);
    if (rc)
        cJSON_AddStringToObject(out, "error", error.message);
    char *reply = cJSON_PrintUnformatted(out);
    if (reply) {
        ipc_send(c->handle, reply, strlen(reply));
        free(reply);
    }
    cJSON_Delete(request);
    cJSON_Delete(out);
    ipc_close(c->handle);
    free(c);
}
#ifndef _WIN32
static volatile sig_atomic_t interrupted;
static void interrupt_handler(int signal_number) {
    (void)signal_number;
    interrupted = 1;
}
#endif
int blitz_service_run(const downloader_config_t *cfg, downloader_error_t *e) {
    char *directory = ipc_data_directory(cfg, e);
    if (!directory)
        return -1;
    char *lockpath = file_join(directory, "service.lock");
    file_lock_t *lock = NULL;
    file_error_t f = {0};
    if (!lockpath || file_lock_open(lockpath, &lock, &f)) {
        free(directory);
        free(lockpath);
        return fail(e, "Another Blitz service already owns this directory.");
    }
    free(lockpath);
    downloader_config_t config = *cfg;
    config.data_directory = directory;
    service_t s = {0};
    int rc = downloader_open(&config, &s.downloader, e);
    ipc_listener_t *listener = NULL;
    thread_pool_t *workers = NULL;
    if (!rc) {
        s.sync = thread_sync_create();
        workers = thread_pool_create(8);
        if (!s.sync || !workers)
            rc = fail(e, "Unable to start service workers.");
    }
    if (!rc)
        rc = ipc_listen(directory, &listener, e);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, interrupt_handler);
    signal(SIGINT, interrupt_handler);
#endif
    while (!rc && !stopping(&s)) {
#ifndef _WIN32
        if (interrupted)
            break;
#endif
        collect_notices(&s);
        ipc_handle_t h = ipc_accept(listener);
        if (h == IPC_INVALID)
            continue;
        connection_t *c = malloc(sizeof(*c));
        if (!c) {
            ipc_close(h);
            continue;
        }
        c->service = &s;
        c->handle = h;
        if (thread_pool_submit(workers, serve, c)) {
            ipc_close(h);
            free(c);
        }
    }
    // Keep the listener bound until every accepted operation and checkpoint is
    // finished; startup cannot replace this owner's socket while it drains.
    thread_pool_destroy(workers);
    if (s.downloader && downloader_close(s.downloader, e))
        rc = -1;
    ipc_listener_close(listener);
    thread_sync_destroy(s.sync);
    file_lock_close(lock);
    free(directory);
    return rc;
}
int blitz_service_stop(const downloader_config_t *cfg, downloader_error_t *e) {
    char *dir = blitz_service_connect(cfg, NULL, 0, e);
    if (!dir)
        return -1;
    cJSON *request = blitz_request("stop"), *reply = blitz_rpc(dir, request, e);
    cJSON_Delete(request);
    if (!reply) {
        free(dir);
        return -1;
    }
    cJSON_Delete(reply);
    uint64_t deadline = actions_monotonic_ms() + 90000;
    while (actions_monotonic_ms() < deadline) {
        ipc_handle_t h = ipc_connect(dir, NULL);
        if (h == IPC_INVALID) {
            free(dir);
            return 0;
        }
        ipc_close(h);
        ipc_sleep(100);
    }
    free(dir);
    return fail(e, "Service is still checkpointing; shutdown has been requested.");
}

// Hold the launcher lock across shutdown and replacement. A browser reconnect
// must not start an older executable while the selected service is checkpointing.
char *blitz_service_restart(const downloader_config_t *cfg, const char *exe, downloader_error_t *e) {
    char *dir = ipc_data_directory(cfg, e);
    char *path = dir ? file_join(dir, "service-start.lock") : NULL;
    file_lock_t *lock = NULL;
    file_error_t f = {0};
    if (!path || file_lock_open(path, &lock, &f)) {
        free(path);
        free(dir);
        fail(e, "Another launcher is updating the service. Try again shortly.");
        return NULL;
    }
    free(path);
    downloader_config_t config = *cfg;
    config.data_directory = dir;
    ipc_handle_t h = ipc_connect(dir, NULL);
    int rc = 0;
    if (h != IPC_INVALID) {
        ipc_close(h);
        rc = blitz_service_stop(&config, e);
    }
    if (!rc)
        rc = ipc_spawn_service(exe, &config, e);
    char *connected = NULL;
    uint64_t deadline = actions_monotonic_ms() + 10000;
    while (!rc && actions_monotonic_ms() < deadline) {
        h = ipc_connect(dir, NULL);
        if (h != IPC_INVALID) {
            ipc_close(h);
            connected = blitz_service_connect(&config, NULL, 0, e);
            break;
        }
        ipc_sleep(50);
    }
    if (!rc && !connected)
        fail(e, "Replacement service unavailable. Check service.log, then retry Restart service.");
    file_lock_close(lock);
    free(dir);
    return connected;
}
