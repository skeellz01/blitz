#include "downloader.h"
#include "file.h"
#include "thread.h"
#include <stdlib.h>
#include <string.h>
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #x, error.message);                      \
            abort();                                                                                         \
        }                                                                                                    \
    } while (0)
// This test grants then revokes a power preference using a fake executor.
// Any execution after revocation fails the test instead of reaching the OS.
static int forbidden_action(void *arg, action_t action, const char *path, actions_error_t *error) {
    (void)arg;
    (void)action;
    (void)path;
    (void)error;
    fputs("An explicitly cancelled fake completion action was invoked.\n", stderr);
    abort();
}
static void wait_completed(downloader_t *context, uint64_t id, downloader_error_t error) {
    uint64_t deadline = actions_monotonic_ms() + 15000;
    thread_sync_t *sync = thread_sync_create();
    CHECK(sync);
    for (;;) {
        downloader_snapshot_t s = {0};
        CHECK(!downloader_history(context, &s, &error));
        int completed = 0;
        for (size_t i = 0; i < s.count; i++)
            if (s.records[i].id == id)
                completed = s.records[i].status == DB_COMPLETED;
        CHECK(s.enabled_action == SETTINGS_ACTION_NONE);
        downloader_snapshot_clear(&s);
        if (completed)
            break;
        CHECK(actions_monotonic_ms() < deadline);
        thread_sync_lock(sync);
        thread_sync_wait_for(sync, 10);
        thread_sync_unlock(sync);
    }
    thread_sync_destroy(sync);
}
int main(int argc, char **argv) {
    downloader_error_t error = {0};
    CHECK(argc == 3);
    char *data = file_join(argv[2], "data"), *downloads = file_join(argv[2], "downloads");
    CHECK(data && downloads);
    downloader_config_t config = {data, downloads, 0};
    downloader_t *context = NULL;
    downloader_services_t services = {{forbidden_action, NULL}, NULL, NULL};
    CHECK(!downloader_open_with_services(&config, &services, &context, &error));
    settings_t settings = {0};
    char *override = NULL;
    CHECK(!downloader_get_settings(context, &settings, &override, &error));
    free(override);
    free(settings.download_directory);
    settings.download_directory = file_string_copy(downloads);
    settings.completion_action = SETTINGS_ACTION_SHUTDOWN;
    CHECK(!downloader_update_settings(context, &settings, &error));
    settings_clear(&settings);
    char manual[2048], browser[2048];
    snprintf(manual, sizeof(manual), "%s/normal/manual-core.zip", argv[1]);
    snprintf(browser, sizeof(browser), "%s/normal/browser-core.zip", argv[1]);
    uint64_t manual_id;
    CHECK(!start_download(context, manual, &manual_id, &error));
    CHECK(!downloader_enable_on_complete_action(context, &error));
    downloader_snapshot_t s = {0};
    CHECK(!downloader_history(context, &s, &error));
    CHECK(s.enabled_action == SETTINGS_ACTION_SHUTDOWN);
    downloader_snapshot_clear(&s);
    downloader_browser_result_t prepared = {0}, duplicate = {0};
    CHECK(!downloader_browser_prepare(context, browser, "core-token", &prepared, &error));
    CHECK(prepared.handoff == 1);
    CHECK(!downloader_browser_prepare(context, browser, "core-token", &duplicate, &error));
    CHECK(prepared.id == duplicate.id);
    CHECK(!downloader_history(context, &s, &error));
    CHECK(s.enabled_action == SETTINGS_ACTION_NONE);
    CHECK(s.active == 0);
    downloader_snapshot_clear(&s);
    CHECK(!downloader_browser_commit(context, "core-token", &duplicate, &error));
    CHECK(duplicate.handoff == 2);
    wait_completed(context, prepared.id, error);
    CHECK(!downloader_history(context, &s, &error));
    CHECK(!s.queue_running);
    for (size_t i = 0; i < s.count; i++)
        if (s.records[i].id == manual_id)
            CHECK(s.records[i].status == DB_QUEUED);
    downloader_snapshot_clear(&s);
    CHECK(!downloader_browser_prepare(context, browser, "held-core", &prepared, &error));
    CHECK(!downloader_start_queue(context, &error));
    wait_completed(context, manual_id, error);
    CHECK(!downloader_browser_lookup(context, "held-core", &duplicate, &error));
    CHECK(duplicate.handoff == 1 && duplicate.status == DB_QUEUED);
    CHECK(!downloader_browser_abort(context, "held-core", &duplicate, &error));
    CHECK(duplicate.handoff == 3);
    CHECK(downloader_browser_commit(context, "held-core", &duplicate, &error) == -1);
    CHECK(!downloader_browser_abort(context, "late-core", &duplicate, &error));
    CHECK(duplicate.handoff == 3);
    CHECK(downloader_browser_prepare(context, browser, "late-core", &duplicate, &error) == -1);
    CHECK(!downloader_close(context, &error));
    free(data);
    free(downloads);
    return 0;
}
