#include "settings.h"
#include "actions.h"
#include "file.h"
#include "thread.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)

static int executed;
static int fake_execute(void *argument, action_t action, const char *path, actions_error_t *error) {
    (void) error;
    CHECK(argument == &executed && action == ACTION_OPEN_FILE && file_is_absolute(path));
    executed++;
    return 0;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    char *root = file_absolute(argv[1]);
    CHECK(root && file_make_dirs(root, NULL) == 0);
    CHECK(file_remove_tree(root, NULL) == 0 && file_make_dirs(root, NULL) == 0);
    char *path = file_join(root, "settings.ini");
    settings_t defaults = {0}, missing = {0};
    settings_error_t error = {0};
    CHECK(settings_defaults(&defaults, &error) == 0);
    CHECK(defaults.completion_action == SETTINGS_ACTION_NONE && file_is_absolute(defaults.download_directory));
    CHECK(settings_load(path, &missing, &error) == 0);
    CHECK(strcmp(defaults.download_directory, missing.download_directory) == 0);
    settings_clear(&missing);
#ifdef _WIN32
    char *directory = file_join(root, "downloads-文件");
#else
    char *directory = file_join(root, "downloads-文件-\"quoted\"-\\slash\nnewline\ttab");
#endif
    settings_t settings = {directory, SETTINGS_ACTION_RESTART};
    CHECK(settings_validate(&settings, &error) == 0);
    CHECK(settings_save(path, &settings, &error) == 0);
    settings_t loaded = {0}, copied = {0};
    CHECK(settings_load(path, &loaded, &error) == 0 && settings_copy(&copied, &loaded, &error) == 0);
    CHECK(strcmp(directory, loaded.download_directory) == 0 && loaded.completion_action == SETTINGS_ACTION_RESTART);
    settings_clear(&loaded);
    CHECK(strcmp(directory, copied.download_directory) == 0);
    settings_clear(&copied);

    settings_t invalid = {(char *) "relative", SETTINGS_ACTION_NONE};
    CHECK(settings_validate(&invalid, &error) == -1);
    invalid.download_directory = directory;
    invalid.completion_action = (completion_action_t) 20;
    CHECK(settings_validate(&invalid, &error) == -1);
    char *not_directory = file_join(root, "regular-file");
    CHECK(not_directory && file_write_atomic(not_directory, "x", 1, NULL) == 0);
    invalid.download_directory = not_directory;
    invalid.completion_action = SETTINGS_ACTION_NONE;
    CHECK(settings_validate(&invalid, &error) == -1);
    free(not_directory);

    // A failed atomic save leaves the previous file intact.
    char *blocked = file_join(root, "settings.ini.tmp");
    CHECK(blocked && file_make_dirs(blocked, NULL) == 0);
    settings.completion_action = SETTINGS_ACTION_OPEN_FILE;
    CHECK(settings_save(path, &settings, &error) == -1);
    CHECK(settings_load(path, &loaded, &error) == 0 && loaded.completion_action == SETTINGS_ACTION_RESTART);
    settings_clear(&loaded);
    CHECK(file_remove_tree(blocked, NULL) == 0);
    free(blocked);

    const char *malformed[] = {
        "version=2\ndownload_directory=\"/tmp\"\ncompletion_action=0\n",
        "version=1\nversion=1\ndownload_directory=\"/tmp\"\ncompletion_action=0\n",
        "version=1\ndownload_directory=\"relative\"\ncompletion_action=0\n",
        "version=1\ndownload_directory=\"/tmp\\q\"\ncompletion_action=0\n",
        "version=1\ndownload_directory=\"/tmp\"\ncompletion_action=9\n",
        "version=1\ndownload_directory=\"/tmp\"junk\ncompletion_action=0\n",
        "version=1\ndownload_directory=\"/tmp\"\ncompletion_action=0\nunknown=yes\n",
        "version=1\ndownload_directory=\"/tmp\"\n",
        "version=1\ndownload_directory=\"/tmp/\xc0\xaf\"\ncompletion_action=0\n"
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        size_t length = strlen(malformed[i]);
        CHECK(file_write_atomic(path, malformed[i], length, NULL) == 0);
        CHECK(settings_load(path, &loaded, &error) == -1 && loaded.download_directory == NULL);
        CHECK(strstr(error.message, "preserved") != NULL);
        unsigned char *unchanged = NULL;
        size_t size;
        CHECK(file_read_all(path, &unchanged, &size, NULL) == 0);
        CHECK(size == length && memcmp(unchanged, malformed[i], size) == 0);
        free(unchanged);
    }
    const char embedded_zero[] = "version=1\0completion_action=0";
    CHECK(file_write_atomic(path, embedded_zero, sizeof(embedded_zero), NULL) == 0);
    CHECK(settings_load(path, &loaded, &error) == -1);

    actions_error_t action_error = {0};
    actions_executor_t executor = {fake_execute, &executed};
    CHECK(actions_start(ACTION_OPEN_FILE, "relative", &executor, &action_error) == NULL);
    CHECK(actions_start((action_t) 99, directory, &executor, &action_error) == NULL);
    actions_request_t *request = actions_start(ACTION_OPEN_FILE, directory, &executor, &action_error);
    CHECK(request && actions_poll(request, &action_error) == 1 && executed == 1);
    actions_release(request);
    // Timed waits release/reacquire the lock and use elapsed, monotonic time.
    thread_sync_t *sync = thread_sync_create();
    CHECK(sync != NULL);
    thread_sync_lock(sync);
    uint64_t before = actions_monotonic_ms();
    CHECK(thread_sync_wait_for(sync, 20) == 1);
    CHECK(actions_monotonic_ms() - before >= 15);
    thread_sync_unlock(sync);
    thread_sync_destroy(sync);
    settings_clear(&settings);
    settings_clear(&defaults);
    free(path);
    CHECK(file_remove_tree(root, NULL) == 0);
    free(root);
    puts("Settings and fake action tests passed.");
    return 0;
}
