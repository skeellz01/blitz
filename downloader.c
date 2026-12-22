// The scheduler is the sole database writer. Coordinators manage whole files;
// their transfer workers report durable checkpoints back through its message queue.
//
// Created by Usman Yusuf on 20/10/2026.
//

#include "downloader.h"
#include "file.h"
#include "net.h"
#include "thread.h"
#include "hash.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct active_job active_job_t;
// Commands and worker events share one FIFO so cancellation, checkpoints, and
// completion commits have an explicit order. Message routing relies on event grouping.
typedef enum {
    COMMAND_BROWSER_PREPARE, COMMAND_BROWSER_LOOKUP, COMMAND_BROWSER_COMMIT, COMMAND_BROWSER_ABORT,
    COMMAND_ADD, COMMAND_RESUME, COMMAND_TOGGLE_PAUSE, COMMAND_CANCEL, COMMAND_START, COMMAND_HISTORY, COMMAND_CLOSE,
    COMMAND_GET_SETTINGS, COMMAND_SET_SETTINGS, COMMAND_ENABLE_ACTION, COMMAND_DISABLE_ACTION, COMMAND_NOTICE, COMMAND_RESOLVE, COMMAND_CLEAR,
    EVENT_ACTION_BEGIN, EVENT_ACTION,
    EVENT_PLAN, EVENT_CHECKPOINT, EVENT_DESTINATION, EVENT_PUBLISH_BEGIN, EVENT_FINISHED
} message_kind_t;

typedef struct action_job action_job_t;
typedef struct notice_node notice_node_t;

typedef struct message {
    message_kind_t kind;
    struct message *next;
    int done;
    int result;
    char error[256];
    const char *url;
    const char *browser_token;
    downloader_browser_result_t *browser_result;
    uint64_t id;
    size_t cleared;
    active_job_t *job;
    int64_t bytes;
    int outcome;
    int paused;
    int pause_intent; // 0 toggles, 1 pauses, -1 resumes.
    char *destination;
    downloader_snapshot_t *snapshot;
    settings_t *settings;
    const settings_t *new_settings;
    char *override;
    downloader_notice_t *notice;
    action_job_t *action_job;
    const downloader_recovery_request_t *recovery_request;
} message_t;

struct downloader {
    db_t *database;
    char *data_directory;
    char *downloads_directory;
    char *directory_override;
    char *settings_path;
    settings_t settings;
    downloader_services_t services;
    thread_pool_t *action_workers;
    action_job_t *action_requests;
    action_job_t *pending_power; // Protected by messages until native issue.
    size_t action_starting;
    int actions_stopping; // Protected by messages, including action workers.
    notice_node_t *notices_head;
    notice_node_t *notices_tail;
    completion_action_t enabled_action;
    int run_active;
    int run_failed;
    size_t run_completed;
    int countdown;
    uint64_t deadline;
    int64_t checkpoint_size;
    thread_sync_t *messages;
    message_t *head;
    message_t *tail;
    thread_pool_t *scheduler;
    thread_pool_t *coordinators;
    active_job_t *active[DOWNLOAD_ACTIVE_LIMIT];
    size_t active_count;
    uint64_t next_attempt;
    int enabled;
    // Explicit single-job resumes do not grant permission to start older work.
    uint64_t *requested;
    size_t requested_count;
    int closing;
    char fatal[256];
};

struct notice_node {
    downloader_notice_t notice;
    notice_node_t *next;
};

struct action_job {
    downloader_t *context;
    action_t action;
    uint64_t id;
    char *path;
    actions_request_t *request;
    action_job_t *next;
};

static uint64_t clock_ms(downloader_t *context) {
    return context->services.monotonic_ms != NULL ?
        context->services.monotonic_ms(context->services.clock_argument) : actions_monotonic_ms();
}

static void notify(downloader_t *context, downloader_notice_kind_t kind, uint64_t id,
                   completion_action_t action, const char *text) {
    notice_node_t *node = calloc(1, sizeof(*node));
    if (node == NULL) return;
    node->notice.kind = kind;
    node->notice.id = id;
    node->notice.action = action;
    snprintf(node->notice.message, sizeof(node->notice.message), "%s", text);
    if (context->notices_tail != NULL) context->notices_tail->next = node;
    else context->notices_head = node;
    context->notices_tail = node;
}

// Revoke both the countdown and an unclaimed power request. Clearing only the
// visible timer would leave an already queued action able to run.
static void disable_on_complete_action(downloader_t *context, const char *reason) {
    thread_sync_lock(context->messages);
    int pending = context->pending_power != NULL;
    completion_action_t action = context->enabled_action;
    if (pending && action == SETTINGS_ACTION_NONE) action = (completion_action_t) context->pending_power->action;
    context->pending_power = NULL;
    thread_sync_unlock(context->messages);
    if (context->enabled_action != SETTINGS_ACTION_NONE || context->countdown || pending)
        notify(context, DOWNLOAD_NOTICE_DISABLED, 0, action, reason);
    context->enabled_action = SETTINGS_ACTION_NONE;
    context->countdown = 0;
}

static int has_waiting(downloader_t *context) {
    for (size_t i = 0; i < db_count(context->database); i++) {
        db_status_t status = db_at(context->database, i)->status;
        if (status == DB_QUEUED || status == DB_PAUSED) return 1;
    }
    return 0;
}

struct active_job {
    downloader_t *context;
    db_record_t record; // Coordinator-owned copy; workers only read the plan.
    thread_sync_t *state;
    int paused;
    // Let an already draining attempt finish before dispatching its resume.
    int resume_requested;
    int canceled, publishing;
    int failed;
    int identity_changed; // Workers set this under state; the coordinator records the issue.
    char failure[256];
    char *directory;
    downloader_progress_t progress; // Protected by state.
    int64_t recovered_bytes;
};

// Context open/close belong to the controlling thread. Enforcing the single
// owner also prevents one context from cleaning up curl beneath another one.
static int context_open;

static int fail(downloader_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

static int64_t now_seconds(void) {
    time_t value = time(NULL);
    return value < 0 ? 0 : (int64_t) value;
}

int downloader_partition(int64_t size, unsigned workers, unsigned index,
                         int64_t *start, int64_t *end) {
    if (size <= 0 || workers == 0 || workers > DOWNLOAD_WORKER_LIMIT ||
        workers > size || index >= workers || start == NULL || end == NULL) return -1;
    int64_t base = size / workers, extra = size % workers;
    *start = base * index + (index < extra ? index : extra);
    *end = *start + base + (index < extra ? 1 : 0) - 1;
    return 0;
}

static void job_failure(active_job_t *job, const char *message) {
    thread_sync_lock(job->state);
    if (!job->failed) snprintf(job->failure, sizeof(job->failure), "%s", message);
    job->failed = 1;
    thread_sync_unlock(job->state);
}

static const char* text_or_empty(const char *value) { return value != NULL ? value : ""; }

static int set_candidate(db_record_t *record, const char *url, const net_resource_info_t *info) {
    char *original = file_string_copy(url);
    char *effective = file_string_copy(info != NULL ? info->effective_url : "");
    char *etag = file_string_copy(info != NULL ? info->etag : "");
    if (original == NULL || effective == NULL || etag == NULL) {
        free(original); free(effective); free(etag); return -1;
    }
    free(record->candidate_url); free(record->candidate_effective_url); free(record->candidate_etag);
    record->candidate_url = original; record->candidate_effective_url = effective; record->candidate_etag = etag;
    record->candidate_size = info != NULL ? info->file.size : -1;
    record->candidate_ranges = info != NULL ? info->file.supports_ranges : 0;
    snprintf(record->candidate_sha256, 65, "%s", info != NULL ? info->sha256 : "");
    return 0;
}

static void clear_recovery(db_record_t *record) {
    free(record->candidate_url); free(record->candidate_effective_url); free(record->candidate_etag);
    record->candidate_url = record->candidate_effective_url = record->candidate_etag = NULL;
    record->candidate_sha256[0] = 0; record->candidate_size = -1; record->candidate_ranges = 0;
    record->issue = DB_ISSUE_NONE; record->recovery = DB_RECOVERY_NONE;
}

static void job_attention(active_job_t *job, db_issue_t issue, const char *url,
                           const net_resource_info_t *info, const char *message) {
    if (job->record.issue_revision == UINT64_MAX || set_candidate(&job->record, url, info) != 0) {
        job_failure(job, "Unable to save file-change recovery information."); return;
    }
    job->record.issue = issue; job->record.recovery = DB_RECOVERY_NONE;
    job->record.issue_revision++;
    job_failure(job, message);
}

static void network_failure(active_job_t *job, const net_error_t *error) {
    if (error->kind == NET_ERROR_SOURCE_CHANGED) {
        thread_sync_lock(job->state);
        job->identity_changed = 1;
        thread_sync_unlock(job->state);
    }
    job_failure(job, error->message);
}

static void transfer_progress(void *argument, int64_t bytes) {
    active_job_t *job = argument;
    thread_sync_lock(job->state);
    // A valid request cannot exceed INT64_MAX, but aggregate telemetry should
    // remain defined even if a future transfer strategy repeats body bytes.
    if (bytes <= INT64_MAX - job->progress.received_bytes)
        job->progress.received_bytes += bytes;
    job->progress.live_bytes = job->progress.received_bytes <= INT64_MAX - job->recovered_bytes ?
        job->recovered_bytes + job->progress.received_bytes : INT64_MAX;
    thread_sync_unlock(job->state);
}

static void transfer_phase(active_job_t *job, downloader_phase_t phase) {
    thread_sync_lock(job->state);
    job->progress.phase = phase;
    thread_sync_unlock(job->state);
}

static int job_canceled(void *argument) {
    active_job_t *job = argument;
    thread_sync_lock(job->state);
    int canceled = job->canceled;
    thread_sync_unlock(job->state);
    return canceled;
}

static int job_stopped(active_job_t *job) {
    thread_sync_lock(job->state);
    int stopped = job->paused || job->failed || job->canceled;
    thread_sync_unlock(job->state);
    return stopped;
}

static void pause_active(downloader_t *context) {
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) {
        active_job_t *job = context->active[i];
        if (job != NULL) {
            thread_sync_lock(job->state);
            job->paused = 1;
            thread_sync_unlock(job->state);
        }
    }
}

// Stop dispatch after a durable-save failure: continuing could create files or
// completion actions that the saved history cannot account for.
static void storage_failure(downloader_t *context, const char *message) {
    if (context->fatal[0] == '\0') snprintf(context->fatal, sizeof(context->fatal), "%s", message);
    context->enabled = 0;
    context->run_failed = 1;
    disable_on_complete_action(context, "On-complete action disabled after a storage error.");
    pause_active(context);
}

// A message lives on the sender's stack until the scheduler acknowledges it.
// Waiting releases the queue lock, allowing menu commands and other workers to
// progress while this sender waits for its CSV checkpoint to become durable.
static int send_message(downloader_t *context, message_t *message) {
    thread_sync_lock(context->messages);
    if (context->tail != NULL) context->tail->next = message;
    else context->head = message;
    context->tail = message;
    thread_sync_broadcast(context->messages);
    while (!message->done) thread_sync_wait(context->messages);
    thread_sync_unlock(context->messages);
    return message->result;
}

static void start_action(void *argument) {
    action_job_t *job = argument;
    downloader_t *context = job->context;
    // Claim through the same queue as cancellation and closing. An accepted
    // claim is the issue boundary; native permission handling then runs here.
    message_t begin = {0};
    begin.kind = EVENT_ACTION_BEGIN;
    begin.action_job = job;
    int allowed = send_message(context, &begin) == 0;
    actions_error_t error = {0};
    if (allowed) job->request = actions_start(job->action, job->path,
        context->services.executor.execute != NULL ? &context->services.executor : NULL, &error);
    message_t message = {0};
    message.kind = EVENT_ACTION;
    message.action_job = job;
    message.outcome = allowed ? (job->request != NULL ? 0 : -1) : 1;
    snprintf(message.error, sizeof(message.error), "%s", error.message);
    send_message(context, &message);
}

static void free_action(action_job_t *job) {
    actions_release(job->request);
    free(job->path);
    free(job);
}

static void queue_action(downloader_t *context, completion_action_t action,
                         uint64_t id, const char *path) {
    if (context->closing) return;
    action_job_t *job = calloc(1, sizeof(*job));
    if (job != NULL) {
        job->context = context;
        job->action = action == SETTINGS_ACTION_OPEN_FILE ? ACTION_OPEN_FILE :
                      action == SETTINGS_ACTION_SHUTDOWN ? ACTION_SHUTDOWN : ACTION_RESTART;
        job->id = id;
        job->path = path != NULL ? file_string_copy(path) : NULL;
    }
    int valid = job != NULL && (path == NULL || job->path != NULL);
    // The power expiry caller holds messages while installing this token.
    // Open-file requests do not use the token and can be submitted independently.
    if (valid && action != SETTINGS_ACTION_OPEN_FILE) context->pending_power = job;
    if (!valid || thread_pool_submit(context->action_workers, start_action, job) != 0) {
        if (action != SETTINGS_ACTION_OPEN_FILE) context->pending_power = NULL;
        if (job != NULL) free_action(job);
        notify(context, DOWNLOAD_NOTICE_ACTION_FAILED, id, action, "Unable to queue on-complete action; the download remains completed.");
        return;
    }
    context->action_starting++;
}

static void poll_actions(downloader_t *context) {
    action_job_t **link = &context->action_requests;
    while (*link != NULL) {
        action_job_t *job = *link;
        actions_error_t error = {0};
        int result = context->closing ? 1 : actions_poll(job->request, &error);
        if (result == 0) { link = &job->next; continue; }
        if (!context->closing) notify(context,
            result < 0 ? DOWNLOAD_NOTICE_ACTION_FAILED : DOWNLOAD_NOTICE_ACTION_ACCEPTED,
            job->id, (completion_action_t) job->action,
            result < 0 ? error.message : "On-complete action accepted by the OS launcher.");
        *link = job->next;
        free_action(job);
    }
}

// A queue period includes all work dispatched before it next becomes empty.
// Settings and new work can disable its action without changing download state.
static void check_power(downloader_t *context) {
    if (context->run_active && context->active_count == 0 && !has_waiting(context)) {
        context->run_active = 0;
        if (!context->closing && !context->run_failed && context->run_completed != 0 &&
            context->enabled_action != SETTINGS_ACTION_NONE) {
            uint64_t now = clock_ms(context);
            context->deadline = now <= UINT64_MAX - 60000 ? now + 60000 : UINT64_MAX;
            context->countdown = 1;
            notify(context, DOWNLOAD_NOTICE_COUNTDOWN, 0, context->enabled_action,
                   "Queue completed successfully. On-complete action in 60 seconds. Select 8 or type :cancel to cancel.");
        } else disable_on_complete_action(context, "On-complete action disabled: the queue run did not complete successfully.");
    }
    if (!context->countdown || clock_ms(context) < context->deadline) return;
    // Process queued cancellation/new-work commands before using the approval.
    thread_sync_lock(context->messages);
    if (context->head != NULL) {
        thread_sync_unlock(context->messages);
        return;
    }
    if (context->closing || context->fatal[0] != 0 || context->active_count != 0 || has_waiting(context)) {
        thread_sync_unlock(context->messages);
        disable_on_complete_action(context, "On-complete action disabled because the queue changed.");
        return;
    }
    completion_action_t action = context->enabled_action;
    context->countdown = 0;
    context->enabled_action = SETTINGS_ACTION_NONE;
    context->enabled = 0;
    queue_action(context, action, 0, NULL); // Consume before issuing, even on rejection.
    thread_sync_unlock(context->messages);
}

static int event(active_job_t *job, message_kind_t kind, int64_t bytes, int outcome) {
    message_t message = {0};
    message.kind = kind;
    message.job = job;
    message.bytes = bytes;
    message.outcome = outcome;
    int result = send_message(job->context, &message);
    if (result != 0) job_failure(job, message.error);
    if (result == 0 && message.destination != NULL) {
        free(job->record.destination); job->record.destination = message.destination;
    }
    return result;
}

static char* generation_directory(downloader_t *context, uint64_t id, uint64_t generation) {
    char relative[96];
    snprintf(relative, sizeof(relative), "partials/%" PRIu64 "/%" PRIu64, id, generation);
    return file_join(context->data_directory, relative);
}

static char* piece_path(active_job_t *job, int64_t start, int64_t end) {
    char name[96];
    snprintf(name, sizeof(name), "%020" PRId64 "-%020" PRId64 ".part", start, end);
    return file_join(job->directory, name);
}

static char* temporary_path(const char *path) {
    size_t length = strlen(path);
    char *temporary = length <= SIZE_MAX - 5 ? malloc(length + 5) : NULL;
    if (temporary != NULL) snprintf(temporary, length + 5, "%s.tmp", path);
    return temporary;
}

static int valid_part(active_job_t *job, const char *path, int64_t start, int64_t expected,
                       file_error_t *error) {
    int64_t length;
    int result = file_size(path, &length, error);
    if (result == 1) return 0;
    if (result < 0) return -1;
    if (length != expected) return 0;
    char local[65];
    result = hash_checkpoint_check(path, start, start + expected - 1, local, error);
    if (result != 0) return result;
    // A legacy piece (or a crash before its sidecar commit) has no historical
    // checksum. Verify its bytes against the confirmed version before trusting
    // it; hashing the current local bytes alone would bless existing corruption.
    FILE *remote = tmpfile();
    if (remote == NULL) {
        if (error != NULL) snprintf(error->message, sizeof(error->message), "Unable to create a checkpoint verification stream.");
        return -1;
    }
    net_error_t network = {0};
    result = net_download_range_guarded_cancelable(job->record.effective_url, job->record.etag,
        job->record.total_size, start, start + expected - 1, remote, NULL, job_canceled, job, &network);
    if (result != 0) { network_failure(job, &network); fclose(remote); return -1; }
    char original[65];
    if (fseek(remote, 0, SEEK_SET) != 0 || hash_sha256_stream(remote, original, error) != 0 ||
        hash_sha256_file(path, local, error) != 0) result = -1;
    else if (strcmp(local, original)) result = 0;
    else result = hash_checkpoint_save(path, start, start + expected - 1, local, error) == 0 ? 1 : -1;
    if (fclose(remote) != 0 && result >= 0) {
        if (error != NULL) snprintf(error->message, sizeof(error->message), "Unable to close a checkpoint verification stream.");
        result = -1;
    }
    return result;
}

// Completed names are only created after the bytes have been validated, synced,
// and closed. A killed process can leave .tmp files, but they are never reused.
static int scan_parts(active_job_t *job, int64_t *completed) {
    *completed = 0;
    file_error_t error = {0};
    for (unsigned worker = 0; worker < job->record.worker_count; worker++) {
        int64_t start, end;
        if (downloader_partition(job->record.total_size, job->record.worker_count, worker, &start, &end) != 0) {
            job_failure(job, "The saved worker partition is invalid.");
            return -1;
        }
        while (start <= end && !job_canceled(job)) {
            int64_t length = end - start + 1;
            if (length > job->record.checkpoint_size) length = job->record.checkpoint_size;
            char *path = piece_path(job, start, start + length - 1);
            if (path == NULL) { job_failure(job, "Unable to allocate checkpoint path."); return -1; }
            int found = valid_part(job, path, start, length, &error);
            free(path);
            if (found < 0) { job_failure(job, error.message); return -1; }
            if (found) *completed += length;
            start += length;
        }
    }
    return 0;
}

typedef struct { active_job_t *job; unsigned index; } worker_t;

// Each worker owns a disjoint inclusive range and advances by checkpoint-sized
// requests. Pause/failure is observed between requests, preserving completed pieces.
static void download_share(void *argument) {
    worker_t *worker = argument;
    active_job_t *job = worker->job;
    int64_t start, end;
    if (downloader_partition(job->record.total_size, job->record.worker_count, worker->index, &start, &end) != 0) {
        job_failure(job, "The saved worker partition is invalid.");
        return;
    }
    while (start <= end && !job_stopped(job)) {
        int64_t length = end - start + 1;
        if (length > job->record.checkpoint_size) length = job->record.checkpoint_size;
        char *path = piece_path(job, start, start + length - 1);
        char *temporary = path != NULL ? temporary_path(path) : NULL;
        file_error_t file_error = {0};
        net_error_t net_error = {0};
        if (temporary == NULL) {
            free(path);
            job_failure(job, "Unable to allocate checkpoint path.");
            return;
        }
        int found = valid_part(job, path, start, length, &file_error);
        if (found < 0) job_failure(job, file_error.message);
        if (found == 0) {
            FILE *output = file_open(temporary, "wb", &file_error);
            int result = -1;
            if (output == NULL) job_failure(job, file_error.message);
            else {
                result = net_download_range_guarded_cancelable(job->record.effective_url, job->record.etag,
                    job->record.total_size, start, start + length - 1, output,
                    transfer_progress, job_canceled, job, &net_error);
                if (result != 0) network_failure(job, &net_error);
                if (result == 0 && file_sync(output, &file_error) != 0) {
                    result = -1;
                    job_failure(job, file_error.message);
                }
                if (fclose(output) != 0) { result = -1; job_failure(job, "Unable to close checkpoint file."); }
                if (result == 0 && file_replace(temporary, path, &file_error) != 0) {
                    result = -1;
                    job_failure(job, file_error.message);
                }
                // Data and checksum both reach disk before CSV progress moves.
                // Each worker owns a disjoint range and therefore its sidecar.
                char digest[65];
                if (result == 0 && hash_checkpoint_save(path, start, start + length - 1, digest, &file_error) != 0) {
                    result = -1; job_failure(job, file_error.message);
                }
                if (result == 0) event(job, EVENT_CHECKPOINT, length, 0);
            }
        }
        free(temporary);
        free(path);
        start += length;
    }
}

// Re-read and verify each piece while copying it in range order. A checksum
// checked earlier is insufficient if a local part changed before assembly.
static int assemble(active_job_t *job, const char *ready) {
    file_error_t error = {0};
    char *temporary = temporary_path(ready);
    FILE *output = temporary != NULL ? file_open(temporary, "wb", &error) : NULL;
    if (output == NULL) {
        free(temporary);
        job_failure(job, error.message[0] != '\0' ? error.message : "Unable to allocate assembly path.");
        return -1;
    }
    int result = 0;
    int64_t assembled = 0;
    for (unsigned worker = 0; worker < job->record.worker_count && result == 0; worker++) {
        int64_t start, end;
        if (downloader_partition(job->record.total_size, job->record.worker_count, worker, &start, &end) != 0) {
            result = -1;
            break;
        }
        while (start <= end && result == 0 && !job_canceled(job)) {
            int64_t length = end - start + 1;
            if (length > job->record.checkpoint_size) length = job->record.checkpoint_size;
            char *path = piece_path(job, start, start + length - 1);
            int64_t actual;
            if (path == NULL || file_size(path, &actual, &error) != 0 || actual != length ||
                hash_checkpoint_append(output, path, start, start + length - 1, &error) != 0) result = -1;
            free(path);
            assembled += length;
            start += length;
        }
    }
    if (assembled != job->record.total_size) result = -1;
    if (result == 0) result = file_sync(output, &error);
    if (fclose(output) != 0) result = -1;
    if (result == 0) result = file_replace(temporary, ready, &error);
    free(temporary);
    if (result != 0) job_failure(job, error.message[0] != '\0' ? error.message : "Unable to assemble the complete file.");
    return result;
}

static int full_download(active_job_t *job, const char *ready) {
    char *temporary = temporary_path(ready);
    file_error_t file_error = {0};
    net_error_t net_error = {0};
    FILE *output = temporary != NULL ? file_open(temporary, "wb", &file_error) : NULL;
    if (output == NULL) {
        free(temporary);
        job_failure(job, file_error.message[0] != '\0' ? file_error.message : "Unable to allocate download path.");
        return -1;
    }
    // One full request is safe even without a validator. Its actual size becomes
    // authoritative if the metadata probe was unknown or changed in the meantime.
    char server_sha256[65] = {0};
    int result = net_download_file_checked_cancelable(job->record.effective_url, job->record.etag,
        job->record.total_size, job->record.expected_sha256, output, transfer_progress, job_canceled, job, server_sha256, &net_error);
    if (result != 0) network_failure(job, &net_error);
    if (result == 0 && file_sync(output, &file_error) != 0) { result = -1; job_failure(job, file_error.message); }
    if (fclose(output) != 0) { result = -1; job_failure(job, "Unable to close downloaded file."); }
    int64_t size = 0;
    if (result == 0 && file_size(temporary, &size, &file_error) != 0) { result = -1; job_failure(job, file_error.message); }
    if (result == 0 && job->record.total_size >= 0 && size != job->record.total_size) {
        thread_sync_lock(job->state); job->identity_changed = 1; thread_sync_unlock(job->state);
        job_failure(job, "The full-file response size changed after probing."); result = -1;
    }
    if (result == 0 && *server_sha256) {
        if (*job->record.expected_sha256 && strcmp(job->record.expected_sha256, server_sha256)) {
            thread_sync_lock(job->state); job->identity_changed = 1; thread_sync_unlock(job->state);
            job_failure(job, "The server's whole-file checksum changed during transfer."); result = -1;
        } else memcpy(job->record.expected_sha256, server_sha256, 65);
    }
    if (result == 0) {
        job->record.total_size = size;
        job->record.completed_bytes = size;
        result = event(job, EVENT_PLAN, 0, 0);
    }
    if (result == 0 && file_replace(temporary, ready, &file_error) != 0) { result = -1; job_failure(job, file_error.message); }
    free(temporary);
    return result;
}

static int choose_new_destination(active_job_t *job) {
    message_t message = {0};
    message.kind = EVENT_DESTINATION;
    message.job = job;
    if (send_message(job->context, &message) != 0) {
        job_failure(job, message.error);
        return -1;
    }
    free(job->record.destination);
    job->record.destination = message.destination;
    return 0;
}

static int resolve_destination_name(active_job_t *job) {
    char *original = file_download_name(job->record.url);
    char *preferred = file_download_name_resolved(job->record.url, job->record.effective_url);
    if (original == NULL || preferred == NULL) {
        free(original);
        free(preferred);
        job_failure(job, "Unable to allocate the resolved download name.");
        return -1;
    }
    // The initial reservation precedes HTTP probing. Once redirects are known,
    // reserve the real filename through the scheduler so CSV and collision
    // handling agree. Already-resolved resumes keep their numbered destination.
    const char *current = strrchr(job->record.destination, '/');
    current = current != NULL ? current + 1 : job->record.destination;
#ifdef _WIN32
    const char *backslash = strrchr(current, '\\');
    if (backslash != NULL) current = backslash + 1;
#endif
    const char *current_extension = strrchr(current, '.');
    const char *preferred_extension = strrchr(preferred, '.');
    int update = strcmp(original, preferred) != 0 && preferred_extension != NULL &&
        (current_extension == NULL || strcmp(current_extension, preferred_extension) != 0);
    free(original);
    free(preferred);
    return update ? choose_new_destination(job) : 0;
}

// Final publication can race unrelated writers even after a filename was
// reserved in history. Resolve collisions again without overwriting their files.
static int publish(active_job_t *job, const char *ready) {
    file_error_t error = {0};
    for (;;) {
        int exists = file_exists(job->record.destination, &error);
        if (exists < 0) { job_failure(job, error.message); return -1; }
        if (exists) {
            int64_t size;
            if (file_size(job->record.destination, &size, NULL) == 0 && size == job->record.total_size &&
                file_compare(ready, job->record.destination, &error) == 1) return 0;
            if (choose_new_destination(job) != 0) return -1;
            continue;
        }
        // The final temporary is on the destination filesystem. Exclusive open
        // also protects unrelated files that happen to have our temporary name.
        char *temporary = NULL;
        FILE *output = NULL;
        size_t capacity = strlen(job->record.destination) + 96;
        temporary = malloc(capacity);
        if (temporary == NULL) { job_failure(job, "Unable to allocate publication path."); return -1; }
        for (uint64_t attempt = 0; ; attempt++) {
            snprintf(temporary, capacity, "%s.blitz-%" PRIu64 "-%" PRIu64 ".tmp",
                     job->record.destination, job->record.id, attempt);
            output = file_open(temporary, "wbx", &error);
            if (output != NULL || errno != EEXIST || attempt == UINT64_MAX) break;
        }
        int result = -1;
        if (output != NULL) {
            result = file_append(output, ready, &error);
            if (result == 0) result = file_sync(output, &error);
            if (fclose(output) != 0) result = -1;
            if (result == 0) result = file_publish(temporary, job->record.destination, &error);
            // Ready data remains until the completed CSV update is acknowledged.
            file_remove(temporary, NULL);
        }
        free(temporary);
        if (result == 0) return 0;
        if (result == 1) {
            if (choose_new_destination(job) != 0) return -1;
        } else {
            job_failure(job, error.message[0] != '\0' ? error.message : "Unable to publish downloaded file.");
            return -1;
        }
    }
}

static int candidate_matches(const db_record_t *record, const net_resource_info_t *info) {
    return record->candidate_size == info->file.size && record->candidate_ranges == info->file.supports_ranges &&
        strcmp(text_or_empty(record->candidate_effective_url), info->effective_url) == 0 &&
        strcmp(text_or_empty(record->candidate_etag), info->etag) == 0 &&
        strcmp(record->candidate_sha256, info->sha256) == 0;
}

// Re-probe before deciding whether saved pieces can be reused. A new transfer
// generation isolates restarted content from checkpoints belonging to the old version.
static int prepare_job(active_job_t *job) {
    net_resource_info_t info = {0};
    net_error_t net_error = {0};
    const char *source = job->record.recovery != DB_RECOVERY_NONE ? job->record.candidate_url : job->record.url;
    if (source == NULL || net_get_resource_info_cancelable(source, &info, job_canceled, job, &net_error) != 0) {
        job_failure(job, net_error.message); return -1;
    }
    int parallel = info.file.size > 0 && info.file.supports_ranges && info.etag[0] == '"';
    int same_digest = *job->record.expected_sha256 && *info.sha256 &&
        strcmp(job->record.expected_sha256, info.sha256) == 0 && job->record.total_size == info.file.size;
    int conflicting_digest = *job->record.expected_sha256 && *info.sha256 &&
        strcmp(job->record.expected_sha256, info.sha256) != 0;
    // ETags identify a version at one resource; two unrelated URLs may use the
    // same tag. Only a whole-file digest can bridge those different resources.
    int same_resource = *job->record.etag && strcmp(job->record.etag, info.etag) == 0 &&
        strcmp(job->record.effective_url, info.effective_url) == 0 && job->record.total_size == info.file.size;
    int proven = !conflicting_digest && (same_resource || same_digest);
    int restart = job->record.recovery == DB_RECOVERY_RESTART;
    if ((restart && !candidate_matches(&job->record, &info)) ||
        (!restart && job->record.generation != 0 && (!proven ||
         ((job->record.checkpoint_size > 0 || job->record.recovery == DB_RECOVERY_REPLACE) && !parallel)))) {
        int changed_version = *job->record.etag && *info.etag &&
            strcmp(job->record.effective_url, info.effective_url) == 0 && strcmp(job->record.etag, info.etag);
        int changed_size = job->record.total_size >= 0 && info.file.size >= 0 && job->record.total_size != info.file.size;
        db_issue_t reason = conflicting_digest || changed_version || changed_size ?
            DB_ISSUE_SOURCE_CHANGED : DB_ISSUE_IDENTITY_UNVERIFIABLE;
        job_attention(job, reason, source, &info, restart ? "The file changed again. Review the current source before restarting." :
            reason == DB_ISSUE_SOURCE_CHANGED ? "The link serves a different file. Original parts are preserved." :
            "Cannot verify the original file at this link. Parts are preserved.");
        net_resource_info_clear(&info); return -1;
    }
    int reuse = !restart && proven && parallel && job->record.generation != 0 && job->record.checkpoint_size > 0;
    uint64_t old_generation = job->record.generation;
    if (!reuse && old_generation == UINT64_MAX) {
        net_resource_info_clear(&info); job_failure(job, "Download generations are exhausted."); return -1;
    }
    char *url = file_string_copy(source);
    if (url == NULL) { net_resource_info_clear(&info); job_failure(job, "Unable to copy the selected source."); return -1; }
    free(job->record.url); job->record.url = url;
    if (!reuse) job->record.generation++;
    job->record.total_size = info.file.size;
    if (!reuse) {
        job->record.worker_count = parallel ? (unsigned)(info.file.size < 10 ? info.file.size : 10) : 1;
        job->record.checkpoint_size = parallel ? job->context->checkpoint_size : 0;
        snprintf(job->record.expected_sha256, 65, "%s", info.sha256);
    } else if (*info.sha256) snprintf(job->record.expected_sha256, 65, "%s", info.sha256);
    job->record.actual_sha256[0] = 0;
    free(job->record.effective_url); free(job->record.etag);
    job->record.effective_url = info.effective_url; job->record.etag = info.etag;
    info.effective_url = info.etag = NULL; net_resource_info_clear(&info);
    clear_recovery(&job->record);
    job->record.completed_bytes = 0;
    free(job->directory);
    job->directory = generation_directory(job->context, job->record.id, job->record.generation);
    if (job->directory == NULL) { job_failure(job, "Unable to allocate partial directory."); return -1; }
    file_error_t file_error = {0};
    if (file_make_dirs(job->directory, &file_error) != 0) { job_failure(job, file_error.message); return -1; }
    if (reuse && scan_parts(job, &job->record.completed_bytes) != 0) return -1;
    thread_sync_lock(job->state);
    job->recovered_bytes = job->record.completed_bytes;
    job->progress.live_bytes = job->recovered_bytes; job->progress.workers = job->record.worker_count;
    thread_sync_unlock(job->state);
    // Commit the accepted identity and generation before any superseded data is
    // removed. If saving fails, the original record and its parts stay intact.
    if (event(job, EVENT_PLAN, 0, restart) != 0) return -1;
    if (!restart && resolve_destination_name(job) != 0) return -1;
    transfer_phase(job, DOWNLOAD_TRANSFERRING);
    if (!reuse && old_generation != 0) {
        char *old = generation_directory(job->context, job->record.id, old_generation);
        if (old != NULL) file_remove_tree(old, NULL);
        free(old);
    }
    return 0;
}

// One coordinator owns a file attempt from validation through publication.
// A verified ready file can finish an interrupted publication without fetching it again.
static void coordinate_download(void *argument) {
    active_job_t *job = argument;
    file_error_t error = {0};
    char *ready = NULL;
    int recovered = 0;
    if (job->record.generation != 0 && job->record.issue == DB_ISSUE_NONE && job->record.recovery == DB_RECOVERY_NONE) {
        job->directory = generation_directory(job->context, job->record.id, job->record.generation);
        ready = job->directory != NULL ? file_join(job->directory, "ready.bin") : NULL;
        int64_t size;
        int found = ready != NULL ? file_size(ready, &size, &error) : -1;
        if (found == 0 && job->record.total_size >= 0 && size == job->record.total_size) {
            int checked = hash_checkpoint_check(ready, 0, size - 1, job->record.actual_sha256, &error);
            if (checked == 1) recovered = 1;
            else if (checked < 0) job_failure(job, error.message);
        }
        else if (found < 0) job_failure(job, error.message[0] != '\0' ? error.message : "Unable to inspect ready file.");
    }
    if (!recovered && !job_stopped(job) && prepare_job(job) == 0) {
        free(ready);
        ready = file_join(job->directory, "ready.bin");
        if (ready == NULL) job_failure(job, "Unable to allocate ready path.");
        else if (job->record.checkpoint_size == 0) {
            if (!job_stopped(job) && full_download(job, ready) == 0) recovered = 1;
        } else if (!job_stopped(job)) {
            thread_pool_t *workers = thread_pool_create(job->record.worker_count);
            worker_t tasks[DOWNLOAD_WORKER_LIMIT];
            if (workers == NULL) job_failure(job, "Unable to create transfer workers.");
            else {
                for (unsigned i = 0; i < job->record.worker_count; i++) {
                    tasks[i].job = job;
                    tasks[i].index = i;
                    if (thread_pool_submit(workers, download_share, &tasks[i]) != 0) {
                        job_failure(job, "Unable to submit transfer worker.");
                        break;
                    }
                }
                thread_pool_destroy(workers);
                transfer_phase(job, DOWNLOAD_ASSEMBLING);
                if (!job_stopped(job) && assemble(job, ready) == 0) recovered = 1;
            }
        }
    }
    if (recovered) {
        char digest[65];
        if (hash_checkpoint_save(ready, 0, job->record.total_size - 1, digest, &error) != 0)
            { job_failure(job, error.message); recovered = 0; }
        else {
            memcpy(job->record.actual_sha256, digest, 65);
            if (*job->record.expected_sha256 && strcmp(digest, job->record.expected_sha256)) {
                net_resource_info_t current = {0}; net_error_t detail = {0};
                int probed = net_get_resource_info_cancelable(job->record.url, &current, job_canceled, job, &detail) == 0;
                job_attention(job, DB_ISSUE_CHECKSUM_MISMATCH, job->record.url, probed ? &current : NULL,
                    "SHA-256 mismatch. The downloaded file has not been published.");
                net_resource_info_clear(&current); recovered = 0;
            }
        }
    }
    // Workers never mutate shared metadata. Once they have joined, probe the
    // new version for the recovery dialog and preserve the original identity.
    if (job->identity_changed) {
        net_resource_info_t current = {0}; net_error_t detail = {0};
        int probed = net_get_resource_info_cancelable(job->record.url, &current, job_canceled, job, &detail) == 0;
        job_attention(job, DB_ISSUE_SOURCE_CHANGED, job->record.url, probed ? &current : NULL,
            "The file changed during transfer. Original parts are preserved.");
        net_resource_info_clear(&current); recovered = 0;
    }
    int outcome;
    if (recovered) {
        thread_sync_lock(job->state);
        job->progress.live_bytes = job->record.total_size;
        job->progress.phase = DOWNLOAD_PUBLISHING;
        thread_sync_unlock(job->state);
        // Publication claims its boundary through the same FIFO as cancel.
        // A successful cancel cannot race a coordinator into creating a file.
        outcome = event(job, EVENT_PUBLISH_BEGIN, 0, 0) == 0 && publish(job, ready) == 0 ? 0 : -1;
    }
    else {
        thread_sync_lock(job->state);
        outcome = job->record.issue != DB_ISSUE_NONE ? 2 : job->failed ? -1 : 1;
        thread_sync_unlock(job->state);
    }
    // Keep recovery data until both publication and the scheduler's completed-history
    // update succeed; either operation may be interrupted independently.
    int committed = event(job, EVENT_FINISHED, 0, outcome);
    if (outcome == 0 && committed == 0) {
        char relative[64];
        snprintf(relative, sizeof(relative), "partials/%" PRIu64, job->record.id);
        char *root = file_join(job->context->data_directory, relative);
        if (root != NULL) file_remove_tree(root, NULL);
        free(root);
    }
    free(ready);
    free(job->directory);
    db_record_clear(&job->record);
    thread_sync_destroy(job->state);
    free(job);
}

static int save_record(downloader_t *context, db_record_t *record, char *error) {
    db_error_t db_error = {0};
    record->updated_at = now_seconds();
    if (db_update(context->database, record, &db_error) != 0) {
        snprintf(error, 256, "%s", db_error.message);
        storage_failure(context, db_error.message);
        return -1;
    }
    return 0;
}

// Reserve against both on-disk files and destinations held by other jobs. The
// later exclusive publish remains necessary because external writers bypass history.
static char* reserve_destination(downloader_t *context, const char *url, const char *effective_url,
                                 const char *directory, uint64_t own_id, char *error) {
    char *base = file_download_name_resolved(url, effective_url);
    if (base == NULL) { snprintf(error, 256, "Unable to allocate download name."); return NULL; }
    char *chosen = NULL;
    for (uint64_t suffix = 0; ; suffix++) {
        char *name = file_numbered_name(base, suffix);
        char *path = name != NULL ? file_join(directory, name) : NULL;
        free(name);
        if (path == NULL) { snprintf(error, 256, "Unable to allocate destination path."); break; }
        file_error_t file_error = {0};
        int used = file_exists(path, &file_error);
        if (used < 0) { snprintf(error, 256, "%s", file_error.message); free(path); break; }
        for (size_t i = 0; i < db_count(context->database) && !used; i++) {
            const db_record_t *record = db_at(context->database, i);
            if (record->status != DB_CLEARED && record->id != own_id && strcmp(record->destination, path) == 0) used = 1;
        }
        if (!used) { chosen = path; break; }
        free(path);
        if (suffix == UINT64_MAX) { snprintf(error, 256, "Filename suffixes are exhausted."); break; }
    }
    free(base);
    return chosen;
}

static int create_record(downloader_t *context, message_t *message) {
    if (message->url == NULL || *message->url == '\0') {
        snprintf(message->error, 256, "A download URL is required.");
        return -1;
    }
    db_error_t db_error = {0};
    db_record_t record = {0};
    if (db_next_numbers(context->database, &record.id, &record.queue_order, &db_error) != 0) {
        snprintf(message->error, 256, "%s", db_error.message);
        return -1;
    }
    record.url = file_string_copy(message->url);
    record.effective_url = file_string_copy("");
    record.etag = file_string_copy("");
    record.error = file_string_copy("");
    record.destination = reserve_destination(context, message->url, NULL, context->downloads_directory, 0, message->error);
    if (message->browser_token != NULL) {
        snprintf(record.browser_request, sizeof(record.browser_request), "%s", message->browser_token);
        record.browser_handoff = message->kind == COMMAND_BROWSER_ABORT ? DB_BROWSER_ABORTED : DB_BROWSER_PREPARED;
    }
    record.status = record.browser_handoff == DB_BROWSER_ABORTED ? DB_CLEARED : DB_QUEUED;
    record.total_size = -1;
    record.created_at = record.updated_at = now_seconds();
    int result = -1;
    if (record.url == NULL || record.effective_url == NULL || record.etag == NULL || record.error == NULL) {
        snprintf(message->error, 256, "Unable to allocate download record.");
    } else if (record.destination != NULL) {
        result = db_insert(context->database, &record, &db_error);
        if (result != 0) { snprintf(message->error, 256, "%s", db_error.message); storage_failure(context, db_error.message); }
        else message->id = record.id;
    }
    db_record_clear(&record);
    return result;
}

static int copy_for_id(downloader_t *context, uint64_t id, db_record_t *record, char *error) {
    const db_record_t *saved = NULL;
    if (db_get(context->database, id, &saved, NULL) != 0) { snprintf(error, 256, "Download ID not found."); return -1; }
    if (db_record_copy(record, saved) != 0) { snprintf(error, 256, "Unable to copy download record."); return -1; }
    return 0;
}

// These permissions are scheduler-owned and last only for this service session.
// Paused status remains durable; a resumed manual job does not become browser work.
static int run_requested(downloader_t *context, uint64_t id) {
    for (size_t i = 0; i < context->requested_count; i++)
        if (context->requested[i] == id) return 1;
    return 0;
}

static int request_run(downloader_t *context, uint64_t id, char *error) {
    if (run_requested(context, id)) return 0;
    uint64_t *grown = context->requested_count < SIZE_MAX / sizeof(*grown) - 1 ?
        realloc(context->requested, (context->requested_count + 1) * sizeof(*grown)) : NULL;
    if (grown == NULL) { snprintf(error, 256, "Unable to queue the selected download."); return -1; }
    context->requested = grown;
    context->requested[context->requested_count++] = id;
    return 0;
}

static void forget_run(downloader_t *context, uint64_t id) {
    for (size_t i = 0; i < context->requested_count; i++) if (context->requested[i] == id) {
        context->requested[i] = context->requested[--context->requested_count];
        return;
    }
}

// Copy durable records and sample volatile counters under each job lock. The
// caller owns the result and can retain it while scheduling continues.
static int snapshot(downloader_t *context, downloader_snapshot_t *output, char *error) {
    downloader_snapshot_t copy = {0};
    size_t count = db_count(context->database);
    copy.records = count <= SIZE_MAX / sizeof(db_record_t) ? calloc(count ? count : 1, sizeof(db_record_t)) : NULL;
    if (copy.records == NULL) { snprintf(error, 256, "Unable to allocate history snapshot."); return -1; }
    for (size_t i = 0; i < count; i++) {
        const db_record_t *record = db_at(context->database, i);
        if (record->status == DB_CLEARED) continue;
        if (db_record_copy(&copy.records[copy.count], record) != 0) {
            downloader_snapshot_clear(&copy);
            snprintf(error, 256, "Unable to copy history snapshot.");
            return -1;
        }
        copy.count++;
    }
    copy.progress = calloc(DOWNLOAD_ACTIVE_LIMIT, sizeof(*copy.progress));
    if (copy.progress == NULL) {
        downloader_snapshot_clear(&copy);
        snprintf(error, 256, "Unable to allocate progress snapshot.");
        return -1;
    }
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) {
        active_job_t *job = context->active[i];
        if (job == NULL) continue;
        thread_sync_lock(job->state);
        copy.progress[copy.progress_count] = job->progress;
        copy.progress[copy.progress_count].pause_requested = job->paused && !job->resume_requested;
        copy.progress[copy.progress_count].cancel_requested = job->canceled;
        thread_sync_unlock(job->state);
        copy.progress[copy.progress_count++].sample_ms = clock_ms(context);
    }
    copy.active = context->active_count;
    copy.queue_running = context->enabled;
    copy.pending_actions = context->action_starting;
    for (action_job_t *job = context->action_requests; job != NULL; job = job->next) copy.pending_actions++;
    copy.enabled_action = context->enabled_action;
    uint64_t now = clock_ms(context);
    copy.countdown_ms = !context->countdown ? -1 : now >= context->deadline ? 0 : (int64_t) (context->deadline - now);
    snprintf(copy.error, sizeof(copy.error), "%s", context->fatal);
    *output = copy;
    return 0;
}

static int handle_event(downloader_t *context, message_t *message) {
    active_job_t *job = message->job;
    if (job_canceled(job)) {
        if (message->kind != EVENT_FINISHED) {
            snprintf(message->error, 256, "Download canceled by the user.");
            return -1;
        }
        message->outcome = 3;
    }
    if (message->kind == EVENT_PUBLISH_BEGIN) {
        if (*context->fatal) { snprintf(message->error, 256, "%s", context->fatal); return -1; }
        thread_sync_lock(job->state); job->publishing = 1; thread_sync_unlock(job->state);
        return 0;
    }
    db_record_t record = {0};
    if (copy_for_id(context, job->record.id, &record, message->error) != 0) {
        storage_failure(context, message->error);
        if (message->kind == EVENT_FINISHED) {
            for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) {
                if (context->active[i] == job) { context->active[i] = NULL; context->active_count--; break; }
            }
        }
        return -1;
    }
    int result = 0;
    if (message->kind == EVENT_PLAN) {
        db_record_clear(&record);
        if (db_record_copy(&record, &job->record) != 0) {
            snprintf(message->error, 256, "Unable to copy checkpoint plan.");
            result = -1;
        }
        if (result == 0 && message->outcome != 0) {
            // Restart adopts the new filename in the same durable snapshot as
            // its new generation. A crash cannot leave new bytes under an old
            // version's reserved name.
            char *directory = file_parent(record.destination);
            char *destination = directory != NULL ? reserve_destination(context, record.effective_url,
                record.effective_url, directory, record.id, message->error) : NULL;
            free(directory);
            if (destination == NULL) {
                if (!*message->error) snprintf(message->error, 256, "Unable to reserve the new filename.");
                result = -1;
            } else {
                free(record.destination); record.destination = destination;
                message->destination = file_string_copy(destination);
                if (message->destination == NULL) {
                    snprintf(message->error, 256, "Unable to copy the new filename."); result = -1;
                }
            }
        }
    } else if (message->kind == EVENT_CHECKPOINT) {
        if (message->bytes <= 0 || record.total_size < 0 || message->bytes > record.total_size - record.completed_bytes) {
            snprintf(message->error, 256, "Checkpoint progress is inconsistent.");
            result = -1;
        } else record.completed_bytes += message->bytes;
    } else if (message->kind == EVENT_DESTINATION) {
        char *directory = file_parent(record.destination);
        char *destination = directory != NULL ? reserve_destination(context, record.url, record.effective_url,
                                                                    directory, record.id, message->error) : NULL;
        free(directory);
        if (destination == NULL && message->error[0] == 0) snprintf(message->error, 256, "Unable to resolve the saved destination directory.");
        if (destination == NULL) result = -1;
        else {
            free(record.destination);
            record.destination = destination;
            message->destination = file_string_copy(destination);
            if (message->destination == NULL) { snprintf(message->error, 256, "Unable to copy destination."); result = -1; }
        }
    } else {
        record.status = message->outcome == 0 ? DB_COMPLETED : message->outcome == 1 ? DB_PAUSED :
                        message->outcome == 2 ? DB_NEEDS_ATTENTION : message->outcome == 3 ? DB_CANCELED : DB_FAILED;
        if (message->outcome == 2) {
            net_resource_info_t candidate = {.file = {job->record.candidate_size, job->record.candidate_ranges},
                .effective_url = (char *)text_or_empty(job->record.candidate_effective_url),
                .etag = (char *)text_or_empty(job->record.candidate_etag)};
            memcpy(candidate.sha256, job->record.candidate_sha256, 65);
            if (set_candidate(&record, text_or_empty(job->record.candidate_url), &candidate) != 0) result = -1;
            record.issue = job->record.issue; record.issue_revision = job->record.issue_revision;
            record.recovery = DB_RECOVERY_NONE;
        }
        memcpy(record.actual_sha256, job->record.actual_sha256, 65);
        free(record.error);
        thread_sync_lock(job->state);
        record.error = file_string_copy(message->outcome == 3 ? "Canceled by the user. History and completed checkpoints kept." : message->outcome == 0 ? "" : message->outcome == 1 ?
                                      "Paused at a checkpoint boundary." : job->failure);
        thread_sync_unlock(job->state);
        if (message->outcome == 0) {
            record.total_size = job->record.total_size;
            record.completed_bytes = record.total_size;
        }
        if (record.error == NULL) { snprintf(message->error, 256, "Unable to copy download result."); result = -1; }
    }
    // A second Space can arrive after workers have observed the pause. Preserve
    // that resume intent rather than clearing the flag beneath an exiting worker.
    if (result == 0 && message->kind == EVENT_FINISHED && message->outcome == 1 &&
        job->resume_requested && !context->closing) {
        result = request_run(context, record.id, message->error);
        if (result == 0) record.status = DB_QUEUED;
        else storage_failure(context, message->error);
    }
    if (result == 0 && context->fatal[0] == '\0') result = save_record(context, &record, message->error);
    else if (context->fatal[0] != '\0') { snprintf(message->error, 256, "%s", context->fatal); result = -1; }
    if (result != 0 && message->kind == EVENT_PLAN) storage_failure(context, message->error);
    if (message->kind == EVENT_FINISHED) {
        if (result == 0 && message->outcome == 2)
            notify(context, DOWNLOAD_NOTICE_NEEDS_ATTENTION, record.id, SETTINGS_ACTION_NONE, record.error);
        if (result == 0 && message->outcome == 0) {
            context->run_completed++;
            notify(context, DOWNLOAD_NOTICE_COMPLETED, record.id, SETTINGS_ACTION_NONE, record.destination);
            // Publication and the completed CSV commit both succeeded. The
            // action takes its own path copy; the coordinator may now free job.
            if (!context->closing && context->settings.completion_action == SETTINGS_ACTION_OPEN_FILE)
                queue_action(context, SETTINGS_ACTION_OPEN_FILE, record.id, record.destination);
        } else {
            context->run_failed = 1;
            disable_on_complete_action(context, "On-complete action disabled after a failed or interrupted download.");
        }
    }
    db_record_clear(&record);
    if (result != 0) { free(message->destination); message->destination = NULL; }
    if (message->kind == EVENT_FINISHED) {
        for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) {
            if (context->active[i] == job) { context->active[i] = NULL; context->active_count--; break; }
        }
    }
    return result;
}

// Manual queue permission, browser auto-start, and single-job resumes are
// independent. Paused rows and held/aborted handoffs remain ineligible.
static void dispatch(downloader_t *context) {
    while (!context->closing && context->fatal[0] == '\0' &&
           context->active_count < DOWNLOAD_ACTIVE_LIMIT) {
        const db_record_t *next = NULL;
        for (size_t i = 0; i < db_count(context->database); i++) {
            const db_record_t *record = db_at(context->database, i);
            if (record->browser_handoff != DB_BROWSER_PREPARED && record->browser_handoff != DB_BROWSER_ABORTED &&
                record->status == DB_QUEUED &&
                (context->enabled || record->browser_auto_start || run_requested(context, record->id)) &&
                (next == NULL || record->queue_order < next->queue_order)) next = record;
        }
        if (next == NULL) break;
        if (!context->run_active) {
            context->run_active = 1;
            context->run_failed = 0;
            context->run_completed = 0;
        }
        active_job_t *job = calloc(1, sizeof(active_job_t));
        if (job == NULL) { storage_failure(context, "Unable to allocate active download."); break; }
        job->context = context;
        job->state = thread_sync_create();
        if (job->state == NULL || db_record_copy(&job->record, next) != 0) {
            thread_sync_destroy(job->state);
            free(job);
            storage_failure(context, "Unable to allocate active download state.");
            break;
        }
        forget_run(context, next->id);
        job->progress.id = next->id;
        job->progress.attempt = ++context->next_attempt;
        job->progress.phase = DOWNLOAD_CHECKING;
        job->record.status = DB_ONGOING;
        free(job->record.error);
        job->record.error = file_string_copy("");
        char error[256] = {0};
        if (job->record.error == NULL || save_record(context, &job->record, error) != 0) {
            storage_failure(context, error[0] != '\0' ? error : "Unable to allocate download state.");
            db_record_clear(&job->record);
            thread_sync_destroy(job->state);
            free(job);
            break;
        }
        size_t slot = 0;
        while (context->active[slot] != NULL) slot++;
        context->active[slot] = job;
        context->active_count++;
        if (thread_pool_submit(context->coordinators, coordinate_download, job) != 0) {
            context->active[slot] = NULL;
            context->active_count--;
            context->run_failed = 1;
            disable_on_complete_action(context, "On-complete action disabled after a coordinator failure.");
            job->record.status = DB_FAILED;
            free(job->record.error);
            job->record.error = file_string_copy("Unable to submit download coordinator.");
            if (job->record.error == NULL || save_record(context, &job->record, error) != 0) storage_failure(context, "Unable to save coordinator failure.");
            db_record_clear(&job->record);
            thread_sync_destroy(job->state);
            free(job);
        }
    }
}

static void acknowledge(downloader_t *context, message_t *message) {
    thread_sync_lock(context->messages);
    message->done = 1;
    thread_sync_broadcast(context->messages);
    thread_sync_unlock(context->messages);
}

static int update_settings(downloader_t *context, const settings_t *settings, char *error) {
    settings_t copy = {0};
    settings_error_t detail = {0};
    if (settings_copy(&copy, settings, &detail) != 0) {
        snprintf(error, 256, "%s", detail.message);
        return -1;
    }
    char *directory = file_string_copy(context->directory_override[0] != 0 ?
                                      context->directory_override : copy.download_directory);
    if (directory == NULL) { settings_clear(&copy); snprintf(error, 256, "Unable to copy download directory."); return -1; }
    if (settings_save(context->settings_path, &copy, &detail) != 0) {
        settings_clear(&copy);
        free(directory);
        snprintf(error, 256, "%s", detail.message);
        return -1;
    }
    settings_clear(&context->settings);
    context->settings = copy;
    free(context->downloads_directory);
    context->downloads_directory = directory;
    return 0;
}

// The displayed issue revision is an optimistic concurrency check: a delayed
// dialog must not authorize restarting a different source version.
static int resolve_issue(downloader_t *context, const downloader_recovery_request_t *request, char *error) {
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++)
        if (context->active[i] && context->active[i]->record.id == request->id) {
            snprintf(error, 256, "This download is still stopping. Review recovery after it finishes.");
            return -1;
        }
    db_record_t record = {0};
    int result = copy_for_id(context, request->id, &record, error);
    if (result != 0) return result;
    if ((record.status != DB_NEEDS_ATTENTION && record.status != DB_CANCELED && record.status != DB_FAILED) ||
        record.issue == DB_ISSUE_NONE || record.issue_revision != request->issue_revision) {
        snprintf(error, 256, "This recovery decision is out of date. Review the current download issue."); result = -1;
    } else if (request->choice == DOWNLOAD_RECOVERY_CANCEL) {
        if (record.issue_revision == UINT64_MAX) {
            snprintf(error, 256, "Recovery revisions are exhausted."); result = -1;
        } else {
            record.status = DB_CANCELED; record.recovery = DB_RECOVERY_NONE;
            record.issue_revision++;
        }
    } else if (request->choice == DOWNLOAD_RECOVERY_REPLACE &&
        (request->replacement_url == NULL ||
        (strncmp(request->replacement_url, "https://", 8) && strncmp(request->replacement_url, "http://", 7)) || strpbrk(request->replacement_url, " \t\r\n"))) {
        snprintf(error, 256, "Enter an HTTP or HTTPS replacement link."); result = -1;
    } else if (request->choice == DOWNLOAD_RECOVERY_RESTART &&
        (!*text_or_empty(record.candidate_url) || !*text_or_empty(record.candidate_effective_url))) {
        snprintf(error, 256, "The current source could not be probed. Supply a replacement link first."); result = -1;
    } else if (request->choice == DOWNLOAD_RECOVERY_REPLACE || request->choice == DOWNLOAD_RECOVERY_RESTART) {
        uint64_t unused; db_error_t detail = {0};
        if (db_next_numbers(context->database, &unused, &record.queue_order, &detail) != 0) {
            snprintf(error, 256, "%s", detail.message); result = -1;
        } else {
            if (request->choice == DOWNLOAD_RECOVERY_REPLACE) {
                if (record.issue_revision == UINT64_MAX) {
                    snprintf(error, 256, "Recovery revisions are exhausted."); result = -1;
                } else record.issue_revision++;
                if (result == 0 && set_candidate(&record, request->replacement_url, NULL) != 0) {
                    snprintf(error, 256, "Unable to copy the replacement URL."); result = -1;
                }
                record.recovery = DB_RECOVERY_REPLACE;
            } else record.recovery = DB_RECOVERY_RESTART;
            record.status = DB_QUEUED;
        }
    } else { snprintf(error, 256, "Unknown recovery choice."); result = -1; }
    if (result == 0) result = save_record(context, &record, error);
    db_record_clear(&record);
    return result;
}

static int cancel_download(downloader_t *context, message_t *message) {
    db_record_t record = {0};
    if (copy_for_id(context, message->id, &record, message->error)) return -1;
    active_job_t *job = NULL;
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++)
        if (context->active[i] && context->active[i]->record.id == record.id) job = context->active[i];
    int result = 0;
    if (record.status == DB_CANCELED) { db_record_clear(&record); return 0; }
    if ((record.status != DB_ONGOING && record.status != DB_QUEUED && record.status != DB_PAUSED) ||
        record.browser_handoff == DB_BROWSER_PREPARED || record.browser_handoff == DB_BROWSER_ABORTED) {
        snprintf(message->error, 256, "Select a running, queued, or paused download to cancel."); result = -1;
    } else if (job && job->publishing) {
        snprintf(message->error, 256, "This download is already publishing its finished file and can no longer be canceled."); result = -1;
    } else {
        record.status = DB_CANCELED;
        free(record.error);
        record.error = file_string_copy("Canceled by the user. History and completed checkpoints kept.");
        if (!record.error) { snprintf(message->error, 256, "Unable to copy cancellation state."); result = -1; }
        else result = save_record(context, &record, message->error);
        if (!result) {
            if (job) {
                thread_sync_lock(job->state);
                job->canceled = 1; job->resume_requested = 0;
                thread_sync_unlock(job->state);
            }
            forget_run(context, record.id);
            context->run_failed = 1;
            disable_on_complete_action(context, "On-complete action disabled because a download was canceled.");
        }
    }
    db_record_clear(&record);
    return result;
}

static int toggle_pause(downloader_t *context, message_t *message) {
    db_record_t record = {0};
    if (copy_for_id(context, message->id, &record, message->error) != 0) return -1;
    int result = 0;
    if (record.issue != DB_ISSUE_NONE || record.browser_handoff == DB_BROWSER_PREPARED ||
        (record.status != DB_ONGOING && record.status != DB_QUEUED && record.status != DB_PAUSED)) {
        snprintf(message->error, 256, "Select an active, queued, or paused download. Use r to review failures or file-change warnings.");
        result = -1;
    } else if (message->pause_intent && (record.status == DB_PAUSED) != (message->pause_intent < 0)) {
        snprintf(message->error, 256, "Download state changed. Check the queue and try again.");
        result = -1;
    } else if (record.status == DB_ONGOING) {
        active_job_t *job = NULL;
        for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++)
            if (context->active[i] && context->active[i]->record.id == record.id) job = context->active[i];
        if (job == NULL) { snprintf(message->error, 256, "The selected download is finishing. Try again after it updates."); result = -1; }
        else {
            thread_sync_lock(job->state);
            if (message->pause_intent && (job->paused || job->publishing || job->canceled)) {
                thread_sync_unlock(job->state);
                db_record_clear(&record);
                snprintf(message->error, 256, "Download is busy.");
                return -1;
            }
            message->paused = !(job->paused && !job->resume_requested);
            job->paused = 1;
            job->resume_requested = !message->paused;
            thread_sync_unlock(job->state);
        }
    } else {
        message->paused = record.status != DB_PAUSED;
        if (!message->paused) result = request_run(context, record.id, message->error);
        if (result == 0) {
            record.status = message->paused ? DB_PAUSED : DB_QUEUED;
            result = save_record(context, &record, message->error);
        }
        if (message->paused || result != 0) forget_run(context, record.id);
    }
    if (result == 0) disable_on_complete_action(context, "On-complete action disabled because a download was paused or resumed.");
    db_record_clear(&record);
    return result;
}

// Starting the whole queue remains an explicit request to resume saved pauses.
// Normal dispatch only considers queued rows so a per-job pause stays paused.
static int start_queue(downloader_t *context, char *error) {
    for (size_t i = 0; i < db_count(context->database); i++) {
        const db_record_t *saved = db_at(context->database, i);
        if (saved->status != DB_PAUSED || saved->browser_handoff == DB_BROWSER_PREPARED ||
            saved->browser_handoff == DB_BROWSER_ABORTED) continue;
        db_record_t record = {0};
        if (db_record_copy(&record, saved) != 0) { snprintf(error, 256, "Unable to copy paused download."); return -1; }
        record.status = DB_QUEUED;
        int result = save_record(context, &record, error);
        db_record_clear(&record);
        if (result != 0) return -1;
    }
    for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++) if (context->active[i]) {
        active_job_t *job = context->active[i];
        thread_sync_lock(job->state);
        if (job->paused) job->resume_requested = 1;
        thread_sync_unlock(job->state);
    }
    context->enabled = 1;
    return 0;
}

// Tokens bind a browser ownership decision to one durable job. Replays return
// that job; only a prepared handoff can transition to committed or aborted.
static int browser_command(downloader_t *context, message_t *message) {
    const db_record_t *saved = NULL;
    for (size_t i = 0; i < db_count(context->database); i++) {
        const db_record_t *r = db_at(context->database, i);
        if (!strcmp(r->browser_request, message->browser_token)) { saved = r; break; }
    }
    if (message->kind == COMMAND_BROWSER_PREPARE) {
        disable_on_complete_action(context, "On-complete action disabled by a browser submission.");
        if (saved && strcmp(saved->url, message->url)) {
            snprintf(message->error, 256, "Request identifier is already bound to a different URL."); return -1;
        }
        if (!saved) {
            if (create_record(context, message)) return -1;
            db_get(context->database, message->id, &saved, NULL);
        }
    }
    if (!saved && message->kind == COMMAND_BROWSER_ABORT) {
        // A durable tombstone also aborts a prepare whose network validation is
        // still running on another connection. It must never dispatch later.
        message->url = "https://blitz.invalid/aborted-browser-handoff";
        if (create_record(context, message)) return -1;
        db_get(context->database, message->id, &saved, NULL);
    }
    if (!saved) return 1;
    if (message->kind == COMMAND_BROWSER_COMMIT || message->kind == COMMAND_BROWSER_ABORT) {
        if (saved->browser_handoff == DB_BROWSER_ABORTED && message->kind == COMMAND_BROWSER_COMMIT) {
            snprintf(message->error, 256, "This handoff has been aborted."); return -1;
        }
        if (saved->browser_handoff == DB_BROWSER_PREPARED) {
            db_record_t copy = {0};
            if (db_record_copy(&copy, saved)) { snprintf(message->error, 256, "Unable to copy browser job."); return -1; }
            int commit = message->kind == COMMAND_BROWSER_COMMIT;
            copy.browser_handoff = commit ? DB_BROWSER_COMMITTED : DB_BROWSER_ABORTED; copy.browser_auto_start = commit;
            if (!commit) copy.status = DB_CLEARED;
            int result = save_record(context, &copy, message->error);
            uint64_t id = copy.id; db_record_clear(&copy);
            if (result) return -1;
            db_get(context->database, id, &saved, NULL);
            disable_on_complete_action(context, "On-complete action disabled by a browser handoff.");
        }
    }
    message->browser_result->id = saved->id;
    message->browser_result->handoff = saved->browser_handoff;
    message->browser_result->status = saved->status;
    snprintf(message->browser_result->error, 256, "%s", saved->error);
    return 0;
}

static void scheduler_loop(void *argument) {
    downloader_t *context = argument;
    message_t *close_request = NULL;
    for (;;) {
        thread_sync_lock(context->messages);
        if (context->head == NULL) thread_sync_wait_for(context->messages, 100);
        message_t *message = context->head;
        if (message != NULL) {
            context->head = message->next;
            if (context->head == NULL) context->tail = NULL;
        }
        thread_sync_unlock(context->messages);
        if (message == NULL) {
            poll_actions(context);
            check_power(context);
            continue;
        }
        if (message->kind == EVENT_ACTION_BEGIN) {
            action_job_t *job = message->action_job;
            int power = job->action != ACTION_OPEN_FILE;
            thread_sync_lock(context->messages);
            int allowed = !context->actions_stopping && (!power || context->pending_power == job);
            if (power && context->pending_power == job) context->pending_power = NULL;
            thread_sync_unlock(context->messages);
            message->result = allowed ? 0 : 1;
            if (allowed && power) notify(context, DOWNLOAD_NOTICE_ACTION_ISSUED, 0,
                (completion_action_t) job->action,
                "Power request issued. Cancellation is no longer available for this OS request.");
        } else if (message->kind == EVENT_ACTION) {
            action_job_t *job = message->action_job;
            context->action_starting--;
            if (message->outcome == 0 && !context->closing) {
                job->next = context->action_requests;
                context->action_requests = job;
            } else {
                if (message->outcome < 0 && !context->closing)
                    notify(context, DOWNLOAD_NOTICE_ACTION_FAILED, job->id, (completion_action_t) job->action, message->error);
                free_action(job);
            }
        } else if (message->kind >= EVENT_PLAN) {
            message->result = handle_event(context, message);
        } else if (message->kind == COMMAND_HISTORY) {
            message->result = snapshot(context, message->snapshot, message->error);
        } else if (message->kind == COMMAND_CLOSE) {
            context->closing = 1;
            thread_sync_lock(context->messages);
            context->actions_stopping = 1;
            thread_sync_unlock(context->messages);
            disable_on_complete_action(context, "On-complete action disabled because Blitz is closing.");
            context->enabled = 0;
            pause_active(context);
            close_request = message;
        } else if (message->kind == COMMAND_GET_SETTINGS) {
            settings_error_t detail = {0};
            message->result = settings_copy(message->settings, &context->settings, &detail);
            if (message->result == 0) {
                message->override = file_string_copy(context->directory_override);
                if (message->override == NULL) { settings_clear(message->settings); message->result = -1; }
            }
            if (message->result != 0) snprintf(message->error, 256, "Unable to copy settings.");
        } else if (message->kind == COMMAND_NOTICE) {
            notice_node_t *node = context->notices_head;
            if (node != NULL) {
                *message->notice = node->notice;
                context->notices_head = node->next;
                if (context->notices_head == NULL) context->notices_tail = NULL;
                free(node);
                message->result = 1;
            }
        } else if (message->kind == COMMAND_DISABLE_ACTION) {
            disable_on_complete_action(context, "On-complete action disabled by the user.");
        } else if (context->fatal[0] != '\0') {
            snprintf(message->error, 256, "%s", context->fatal);
            message->result = -1;
        } else if (message->kind == COMMAND_SET_SETTINGS) {
            disable_on_complete_action(context, "On-complete action disabled because settings changed.");
            message->result = update_settings(context, message->new_settings, message->error);
        } else if (message->kind == COMMAND_ENABLE_ACTION) {
            completion_action_t action = context->settings.completion_action;
            if (action != SETTINGS_ACTION_SHUTDOWN && action != SETTINGS_ACTION_RESTART) {
                snprintf(message->error, 256, "Select Shut down or Restart in Settings first.");
                message->result = -1;
            } else if (context->active_count == 0 && !has_waiting(context)) {
                snprintf(message->error, 256, "Cannot enable an on-complete action for an empty queue.");
                message->result = -1;
            } else if (context->run_active && context->run_failed) {
                snprintf(message->error, 256, "This queue run has already failed; enable the action for a later run.");
                message->result = -1;
            } else {
                context->enabled_action = action;
                notify(context, DOWNLOAD_NOTICE_ENABLED, 0, action, "On-complete action enabled for this queue run only.");
            }
        } else if (message->kind <= COMMAND_BROWSER_ABORT) {
            message->result = browser_command(context, message);
        } else if (message->kind == COMMAND_ADD) {
            disable_on_complete_action(context, "On-complete action disabled because new work was submitted.");
            message->result = create_record(context, message);
        } else if (message->kind == COMMAND_CLEAR) {
            // Serialize clearing with dispatch/checkpoints, so a live job's row
            // cannot disappear while its coordinator is still updating it.
            disable_on_complete_action(context, "On-complete action disabled because the queue was cleared.");
            db_error_t detail = {0};
            message->result = db_clear_completed(context->database, &message->cleared, &detail);
            if (message->result != 0) {
                snprintf(message->error, 256, "%s", detail.message);
                storage_failure(context, detail.message);
            }
        } else if (message->kind == COMMAND_START) {
            message->result = start_queue(context, message->error);
        } else if (message->kind == COMMAND_TOGGLE_PAUSE) {
            message->result = toggle_pause(context, message);
        } else if (message->kind == COMMAND_CANCEL) {
            message->result = cancel_download(context, message);
        } else if (message->kind == COMMAND_RESOLVE) {
            disable_on_complete_action(context, "On-complete action disabled because a recovery decision was submitted.");
            message->result = resolve_issue(context, message->recovery_request, message->error);
        } else if (message->kind == COMMAND_RESUME) {
            disable_on_complete_action(context, "On-complete action disabled because a download was requeued.");
            db_record_t record = {0};
            message->result = copy_for_id(context, message->id, &record, message->error);
            if (message->result == 0) {
                int stopping = 0;
                for (size_t i = 0; i < DOWNLOAD_ACTIVE_LIMIT; i++)
                    if (context->active[i] && context->active[i]->record.id == record.id) stopping = 1;
                if (stopping) {
                    snprintf(message->error, 256, "This download is still stopping. Retry after it finishes.");
                    message->result = -1;
                } else if (record.issue != DB_ISSUE_NONE || record.status == DB_NEEDS_ATTENTION) {
                    snprintf(message->error, 256, "Resolve the saved file-change warning before resuming this job.");
                    message->result = -1;
                } else if (record.status != DB_FAILED && record.status != DB_PAUSED && record.status != DB_CANCELED) {
                    snprintf(message->error, 256, "Only failed, paused, or canceled downloads can be resumed.");
                    message->result = -1;
                } else {
                    uint64_t unused;
                    db_error_t error = {0};
                    if (db_next_numbers(context->database, &unused, &record.queue_order, &error) != 0) {
                        snprintf(message->error, 256, "%s", error.message);
                        message->result = -1;
                    } else {
                        record.status = DB_QUEUED;
                        free(record.error);
                        record.error = file_string_copy("");
                        if (record.error == NULL) { snprintf(message->error, 256, "Unable to copy queue state."); message->result = -1; }
                        else message->result = save_record(context, &record, message->error);
                    }
                }
                db_record_clear(&record);
            }
        }
        // Closing cannot acknowledge early: coordinators and action workers still
        // need this scheduler to receive their final events before teardown.
        if (message != close_request) acknowledge(context, message);
        dispatch(context);
        poll_actions(context);
        check_power(context);
        if (close_request != NULL && context->active_count == 0 && context->action_starting == 0) {
            close_request->result = context->fatal[0] != '\0' ? -1 : 0;
            snprintf(close_request->error, 256, "%s", context->fatal);
            acknowledge(context, close_request);
            return;
        }
    }
}

static void release_context(downloader_t *context) {
    thread_pool_destroy(context->coordinators);
    thread_pool_destroy(context->scheduler);
    thread_pool_destroy(context->action_workers);
    while (context->action_requests != NULL) {
        action_job_t *job = context->action_requests;
        context->action_requests = job->next;
        free_action(job);
    }
    while (context->notices_head != NULL) {
        notice_node_t *node = context->notices_head;
        context->notices_head = node->next;
        free(node);
    }
    settings_clear(&context->settings);
    free(context->settings_path);
    free(context->directory_override);
    db_close(context->database);
    thread_sync_destroy(context->messages);
    free(context->data_directory);
    free(context->downloads_directory);
    free(context->requested);
    free(context);
}

int downloader_open_with_services(const downloader_config_t *config, const downloader_services_t *services,
                                  downloader_t **output, downloader_error_t *error) {
    if (output == NULL) return fail(error, "A context output is required.");
    *output = NULL;
    if (context_open) return fail(error, "Only one downloader context may be open in this process.");
    if (config != NULL && (config->checkpoint_size < 0 || config->checkpoint_size > DOWNLOAD_CHECKPOINT_SIZE))
        return fail(error, "Checkpoint size must be between 1 byte and 4 MiB, or 0 for the default.");
    downloader_t *context = calloc(1, sizeof(downloader_t));
    if (context == NULL) return fail(error, "Unable to allocate downloader.");
    file_error_t file_error = {0};
    char *default_data = NULL, *default_downloads = NULL;
    if (file_default_directories(&default_data, &default_downloads, &file_error) != 0) {
        free(context);
        return fail(error, file_error.message);
    }
    free(default_downloads);
    context->data_directory = file_absolute(config != NULL && config->data_directory != NULL ? config->data_directory : default_data);
    free(default_data);
    context->checkpoint_size = config != NULL && config->checkpoint_size != 0 ? config->checkpoint_size : DOWNLOAD_CHECKPOINT_SIZE;
    if (services != NULL) context->services = *services;
    db_error_t db_error = {0};
    int result = context->data_directory != NULL ? 0 : fail(error, "Unable to resolve downloader paths.");
    if (result == 0 && db_open(context->data_directory, &context->database, &db_error) != 0) result = fail(error, db_error.message);
    // The history lock also protects settings; another Blitz cannot race a save.
    settings_error_t settings_error = {0};
    if (result == 0) {
        context->settings_path = file_join(context->data_directory, "settings.ini");
        context->directory_override = config != NULL && config->downloads_directory != NULL ?
            file_absolute(config->downloads_directory) : file_string_copy("");
        if (context->settings_path == NULL || context->directory_override == NULL) result = fail(error, "Unable to allocate settings paths.");
        else if (settings_load(context->settings_path, &context->settings, &settings_error) != 0) result = fail(error, settings_error.message);
    }
    if (result == 0) {
        context->downloads_directory = file_string_copy(context->directory_override[0] != 0 ?
            context->directory_override : context->settings.download_directory);
        if (context->downloads_directory == NULL) result = fail(error, "Unable to allocate download directory.");
        else if (file_check_directory(context->downloads_directory, &file_error) != 0) result = fail(error, file_error.message);
    }
    // Initialization owns the database until ownership passes to the scheduler.
    for (size_t i = 0; result == 0 && i < db_count(context->database); i++) {
        const db_record_t *saved = db_at(context->database, i);
        if (saved->status == DB_ONGOING) {
            db_record_t interrupted = {0};
            if (db_record_copy(&interrupted, saved) != 0) { result = fail(error, "Unable to recover interrupted job."); break; }
            interrupted.status = DB_FAILED;
            free(interrupted.error);
            interrupted.error = file_string_copy("Interrupted before the previous session closed. Retry to recover saved pieces.");
            interrupted.updated_at = now_seconds();
            if (interrupted.error == NULL || db_update(context->database, &interrupted, &db_error) != 0) result = fail(error, db_error.message);
            db_record_clear(&interrupted);
        }
    }
    if (result != 0) { release_context(context); return -1; }
    net_error_t net_error = {0};
    if (net_init(&net_error) != 0) { release_context(context); return fail(error, net_error.message); }
    context->messages = thread_sync_create();
    context->coordinators = thread_pool_create(DOWNLOAD_ACTIVE_LIMIT);
    context->scheduler = thread_pool_create(1);
    context->action_workers = thread_pool_create(1);
    if (context->action_workers == NULL || context->messages == NULL || context->coordinators == NULL || context->scheduler == NULL ||
        thread_pool_submit(context->scheduler, scheduler_loop, context) != 0) {
        release_context(context);
        net_cleanup();
        return fail(error, "Unable to create downloader scheduler.");
    }
    *output = context;
    context_open = 1;
    return 0;
}

int downloader_open(const downloader_config_t *config, downloader_t **output, downloader_error_t *error) {
    return downloader_open_with_services(config, NULL, output, error);
}

int downloader_get_settings(downloader_t *context, settings_t *settings,
                            char **override, downloader_error_t *error) {
    if (context == NULL || settings == NULL || override == NULL) return fail(error, "Settings outputs and a context are required.");
    message_t message = {0};
    message.kind = COMMAND_GET_SETTINGS;
    message.settings = settings;
    if (send_message(context, &message) != 0) return fail(error, message.error);
    *override = message.override;
    return 0;
}

int downloader_update_settings(downloader_t *context, const settings_t *settings, downloader_error_t *error) {
    if (context == NULL || settings == NULL) return fail(error, "Settings and a context are required.");
    message_t message = {0};
    message.kind = COMMAND_SET_SETTINGS;
    message.new_settings = settings;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

static int simple_command(downloader_t *context, message_kind_t kind, downloader_error_t *error) {
    if (context == NULL) return fail(error, "A context is required.");
    message_t message = {0};
    message.kind = kind;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

int downloader_enable_on_complete_action(downloader_t *context, downloader_error_t *error) {
    return simple_command(context, COMMAND_ENABLE_ACTION, error);
}

int downloader_disable_on_complete_action(downloader_t *context, downloader_error_t *error) {
    return simple_command(context, COMMAND_DISABLE_ACTION, error);
}

int downloader_clear_completed(downloader_t *context, size_t *cleared, downloader_error_t *error) {
    if (cleared != NULL) *cleared = 0;
    if (context == NULL) return fail(error, "A context is required.");
    message_t message = {0}; message.kind = COMMAND_CLEAR;
    if (send_message(context, &message) != 0) return fail(error, message.error);
    if (cleared != NULL) *cleared = message.cleared;
    return 0;
}

int downloader_next_notice(downloader_t *context, downloader_notice_t *notice, downloader_error_t *error) {
    if (context == NULL || notice == NULL) return fail(error, "A context and notice output are required.");
    message_t message = {0};
    message.kind = COMMAND_NOTICE;
    message.notice = notice;
    int result = send_message(context, &message);
    return result >= 0 ? result : fail(error, message.error);
}

int start_download(downloader_t *context, const char *url, uint64_t *out_id, downloader_error_t *error) {
    if (context == NULL || url == NULL || out_id == NULL) return fail(error, "A context, URL, and ID output are required.");
    message_t message = {0};
    message.kind = COMMAND_ADD;
    message.url = url;
    if (send_message(context, &message) != 0) return fail(error, message.error);
    *out_id = message.id;
    return 0;
}

int resume_download(downloader_t *context, uint64_t id, downloader_error_t *error) {
    if (context == NULL) return fail(error, "A context is required.");
    message_t message = {0};
    message.kind = COMMAND_RESUME;
    message.id = id;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

int downloader_set_paused(downloader_t *context, uint64_t id, int paused, downloader_error_t *error) {
    if (!context || !id) return fail(error, "A context and positive download ID are required.");
    message_t message = {0};
    message.kind = COMMAND_TOGGLE_PAUSE;
    message.id = id;
    message.pause_intent = paused ? 1 : -1;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

int downloader_toggle_pause(downloader_t *context, uint64_t id, int *paused, downloader_error_t *error) {
    if (context == NULL || paused == NULL) return fail(error, "A context and pause output are required.");
    message_t message = {0}; message.kind = COMMAND_TOGGLE_PAUSE; message.id = id;
    if (send_message(context, &message) != 0) return fail(error, message.error);
    *paused = message.paused;
    return 0;
}

int downloader_cancel(downloader_t *context, uint64_t id, downloader_error_t *error) {
    if (context == NULL || !id) return fail(error, "A context and positive download ID are required.");
    message_t message = {0}; message.kind = COMMAND_CANCEL; message.id = id;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

int downloader_start_queue(downloader_t *context, downloader_error_t *error) {
    if (context == NULL) return fail(error, "A context is required.");
    message_t message = {0};
    message.kind = COMMAND_START;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

int downloader_history(downloader_t *context, downloader_snapshot_t *snapshot_output, downloader_error_t *error) {
    if (context == NULL || snapshot_output == NULL) return fail(error, "A context and history output are required.");
    message_t message = {0};
    message.kind = COMMAND_HISTORY;
    message.snapshot = snapshot_output;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

void downloader_snapshot_clear(downloader_snapshot_t *snapshot_output) {
    if (snapshot_output == NULL) return;
    for (size_t i = 0; i < snapshot_output->count; i++) db_record_clear(&snapshot_output->records[i]);
    free(snapshot_output->records);
    free(snapshot_output->progress);
    memset(snapshot_output, 0, sizeof(*snapshot_output));
}

int downloader_close(downloader_t *context, downloader_error_t *error) {
    if (context == NULL) return 0;
    message_t message = {0};
    message.kind = COMMAND_CLOSE;
    int result = send_message(context, &message);
    release_context(context);
    net_cleanup();
    context_open = 0;
    return result == 0 ? 0 : fail(error, message.error);
}

int downloader_resolve_issue(downloader_t *context, const downloader_recovery_request_t *request,
                             downloader_error_t *error) {
    if (context == NULL || request == NULL) return fail(error, "A context and recovery request are required.");
    message_t message = {0}; message.kind = COMMAND_RESOLVE; message.recovery_request = request;
    return send_message(context, &message) == 0 ? 0 : fail(error, message.error);
}

static int browser_request(downloader_t *context, message_kind_t kind, const char *url,
    const char *token, downloader_browser_result_t *result, downloader_error_t *error) {
    if (!context || !token || !result || !*token || strlen(token) > 96)
        return fail(error, "A context, browser token (1..96 characters), and result are required.");
    for (const char *p = token; *p; p++) if (!((*p >= 'a' && *p <= 'z') ||
        (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_'))
        return fail(error, "Invalid browser request identifier.");
    message_t message = {0}; message.kind = kind; message.url = url;
    message.browser_token = token; message.browser_result = result;
    int rc = send_message(context, &message);
    return rc >= 0 ? rc : fail(error, message.error);
}
int downloader_browser_lookup(downloader_t *c, const char *t, downloader_browser_result_t *r, downloader_error_t *e) {
    return browser_request(c, COMMAND_BROWSER_LOOKUP, NULL, t, r, e);
}
int downloader_browser_prepare(downloader_t *c, const char *url, const char *t,
    downloader_browser_result_t *r, downloader_error_t *e) {
    if (!url || strlen(url) > 16384 || (strncmp(url, "https://", 8) && strncmp(url, "http://", 7)))
        return fail(e, "Only HTTP/HTTPS URLs up to 16 KiB are supported.");
    const char *authority = strstr(url, "://") + 3;
    size_t authority_length = strcspn(authority, "/?#");
    if (!authority_length || memchr(authority, '@', authority_length))
        return fail(e, "Browser URLs must not contain login credentials.");
    for (const unsigned char *p = (const unsigned char *)url; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return fail(e, "Browser URLs must not contain control characters.");
    // Cancel power actions before the potentially blocking public-link probe.
    if (downloader_disable_on_complete_action(c, e)) return -1;
    int existing = downloader_browser_lookup(c, t, r, e);
    if (existing < 0) return -1;
    // Probe outside the scheduler so slow public links do not block history or
    // cancellation. The later command rechecks the token in case abort won the race.
    if (existing == 1) {
        net_file_info_t info = {0}; net_error_t detail = {0};
        if (net_get_file_info_timeout(url, &info, 8000, &detail)) return fail(e, detail.message);
    }
    return browser_request(c, COMMAND_BROWSER_PREPARE, url, t, r, e);
}
int downloader_browser_commit(downloader_t *c, const char *t, downloader_browser_result_t *r, downloader_error_t *e) {
    return browser_request(c, COMMAND_BROWSER_COMMIT, NULL, t, r, e);
}
int downloader_browser_abort(downloader_t *c, const char *t, downloader_browser_result_t *r, downloader_error_t *e) {
    return browser_request(c, COMMAND_BROWSER_ABORT, NULL, t, r, e);
}
