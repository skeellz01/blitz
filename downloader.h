//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef BLITZ_DOWNLOADER_H
#define BLITZ_DOWNLOADER_H

#include "db.h"
#include "settings.h"
#include "actions.h"

#define DOWNLOAD_ACTIVE_LIMIT 3
#define DOWNLOAD_WORKER_LIMIT 10
#define DOWNLOAD_CHECKPOINT_SIZE (4 * 1024 * 1024)

typedef struct downloader downloader_t;
typedef struct { char message[256]; } downloader_error_t;

typedef struct {
    // NULL selects the platform defaults. A context owns the networking lifetime;
    // keep only one live context in a process and close it on its opening thread.
    const char *data_directory;
    const char *downloads_directory;
    // 0 selects 4 MiB. Smaller values are useful for tests or frequent checkpoints.
    int64_t checkpoint_size;
} downloader_config_t;

typedef enum {
    DOWNLOAD_CHECKING, DOWNLOAD_TRANSFERRING, DOWNLOAD_ASSEMBLING, DOWNLOAD_PUBLISHING
} downloader_phase_t;

// Volatile telemetry is separate from durable completed_bytes in history.
// attempt uniquely identifies one dispatch within a context, including retries.
typedef struct {
    uint64_t id, attempt, sample_ms;
    downloader_phase_t phase;
    int64_t live_bytes, received_bytes;
    unsigned workers;
    int pause_requested; // Pause is pending until current requests settle.
    int cancel_requested; // Cancellation is saved; active requests are aborting.
} downloader_progress_t;

typedef struct {
    downloader_progress_t *progress;
    size_t progress_count;
    db_record_t *records;
    size_t count;
    size_t active;
    int queue_running;
    char error[256];
    size_t pending_actions;
    completion_action_t enabled_action;
    int64_t countdown_ms; // -1 when no countdown is pending.
} downloader_snapshot_t;

// Injection is optional. Function arguments must outlive the context; executors
// run on a separate worker and clocks must be monotonic and thread safe.
typedef struct {
    actions_executor_t executor;
    uint64_t (*monotonic_ms)(void *argument);
    void *clock_argument;
} downloader_services_t;

typedef enum {
    DOWNLOAD_NOTICE_COMPLETED, DOWNLOAD_NOTICE_ENABLED, DOWNLOAD_NOTICE_DISABLED,
    DOWNLOAD_NOTICE_COUNTDOWN, DOWNLOAD_NOTICE_ACTION_ISSUED,
    DOWNLOAD_NOTICE_ACTION_ACCEPTED, DOWNLOAD_NOTICE_ACTION_FAILED, DOWNLOAD_NOTICE_NEEDS_ATTENTION
} downloader_notice_kind_t;
typedef struct {
    downloader_notice_kind_t kind;
    uint64_t id;
    completion_action_t action;
    char message[512];
} downloader_notice_t;

int downloader_open(const downloader_config_t *config, downloader_t **context,
                    downloader_error_t *error);
int downloader_open_with_services(const downloader_config_t *config,
                                  const downloader_services_t *services,
                                  downloader_t **context, downloader_error_t *error);
// Settings outputs own their strings. override receives an owned empty string
// when no CLI/session override is present. Clear/free both before reusing them.
int downloader_get_settings(downloader_t *context, settings_t *settings,
                            char **override, downloader_error_t *error);
int downloader_update_settings(downloader_t *context, const settings_t *settings,
                               downloader_error_t *error);
int downloader_enable_on_complete_action(downloader_t *context, downloader_error_t *error);
int downloader_disable_on_complete_action(downloader_t *context, downloader_error_t *error);
// Nonblocking notification retrieval: 1 notice, 0 none, -1 invalid arguments.
int downloader_next_notice(downloader_t *context, downloader_notice_t *notice,
                           downloader_error_t *error);
// Success means accepted and saved, not finished. The queue starts disabled.
int start_download(downloader_t *context, const char *url, uint64_t *out_id,
                   downloader_error_t *error);
int resume_download(downloader_t *context, uint64_t id, downloader_error_t *error);
// Toggle the latest scheduler state, not a potentially stale UI snapshot. A
// resumed job can run independently of the manual queue; paused reports intent.
int downloader_set_paused(downloader_t *context, uint64_t id, int paused, downloader_error_t *error);
int downloader_toggle_pause(downloader_t *context, uint64_t id, int *paused,
                            downloader_error_t *error);
// Cancel queued/paused/running work and retain history and completed checkpoints.
// An accepted cancel aborts requests; final publication already begun must finish.
int downloader_cancel(downloader_t *context, uint64_t id, downloader_error_t *error);
typedef enum { DOWNLOAD_RECOVERY_REPLACE, DOWNLOAD_RECOVERY_RESTART, DOWNLOAD_RECOVERY_CANCEL } downloader_recovery_t;
typedef struct {
    uint64_t id, issue_revision;
    downloader_recovery_t choice;
    const char *replacement_url; // Required only for REPLACE; copied before return.
} downloader_recovery_request_t;

// Accept a decision for the displayed issue revision, not a later file version.
// Network validation happens on a coordinator; failure never discards old parts.
int downloader_resolve_issue(downloader_t *context, const downloader_recovery_request_t *request,
                             downloader_error_t *error);
int downloader_start_queue(downloader_t *context, downloader_error_t *error);
// Clear completed entries from the list; all unfinished jobs remain unchanged.
// Files and parts are retained. cleared may be NULL. On-complete actions are disabled.
int downloader_clear_completed(downloader_t *context, size_t *cleared, downloader_error_t *error);
// A snapshot owns its records and strings. Clear it before reusing the output.
int downloader_history(downloader_t *context, downloader_snapshot_t *snapshot,
                       downloader_error_t *error);
void downloader_snapshot_clear(downloader_snapshot_t *snapshot);
// Stop dispatch, finish current requests/publication, checkpoint, and join threads.
// Do not call other context operations concurrently with close.
int downloader_close(downloader_t *context, downloader_error_t *error);

// Browser callers must distinguish ownership acceptance from transfer completion.
// Only the extension can confirm browser cancellation before committing ownership.
typedef struct {
    uint64_t id;
    unsigned handoff;
    db_status_t status;
    char error[256];
} downloader_browser_result_t;
// Tokens are 1..96 ASCII letters/digits/-/_. Prepare validates without credentials
// and saves a held job. Retrying a token never creates another job.
int downloader_browser_prepare(downloader_t *context, const char *url, const char *token,
    downloader_browser_result_t *result, downloader_error_t *error);
int downloader_browser_lookup(downloader_t *context, const char *token,
    downloader_browser_result_t *result, downloader_error_t *error); // 1 missing.
int downloader_browser_commit(downloader_t *context, const char *token,
    downloader_browser_result_t *result, downloader_error_t *error);
int downloader_browser_abort(downloader_t *context, const char *token,
    downloader_browser_result_t *result, downloader_error_t *error);

// Divide a positive size into contiguous, nearly equal inclusive ranges.
int downloader_partition(int64_t size, unsigned workers, unsigned index,
                         int64_t *start, int64_t *end);

#endif //BLITZ_DOWNLOADER_H
