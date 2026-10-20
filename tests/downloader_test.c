#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "downloader.h"
#include "file.h"
#include "net.h"
#include "thread.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#else
#include <time.h>
#include <unistd.h>
#endif

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)
#define PIECE 65536
#define DATA_SIZE (10 * 3 * PIECE + 7)

static void pause_briefly(void) {
#ifdef _WIN32
    Sleep(10);
#else
    struct timespec delay = {0, 10000000};
    nanosleep(&delay, NULL);
#endif
}

static downloader_t* open_context(const char *root) {
    char *data = file_join(root, "data"), *downloads = file_join(root, "Downloads-文件");
    CHECK(data && downloads);
    downloader_config_t config = {data, downloads, PIECE};
    downloader_t *context = NULL;
    downloader_error_t error = {0};
    if (downloader_open(&config, &context, &error) != 0) {
        fprintf(stderr, "Open failed: %s\n", error.message);
        abort();
    }
    free(data); free(downloads);
    return context;
}

static downloader_snapshot_t history(downloader_t *context) {
    downloader_snapshot_t snapshot = {0};
    downloader_error_t error = {0};
    CHECK(downloader_history(context, &snapshot, &error) == 0);
    return snapshot;
}

static uint64_t enqueue(downloader_t *context, const char *base, const char *path) {
    char url[512];
    CHECK(snprintf(url, sizeof(url), "%s%s", base, path) < (int) sizeof(url));
    uint64_t id = 0;
    downloader_error_t error = {0};
    CHECK(start_download(context, url, &id, &error) == 0 && id != 0);
    return id;
}

static char* control(const char *base, const char *path) {
    char url[512];
    CHECK(snprintf(url, sizeof(url), "%s%s", base, path) < (int) sizeof(url));
    FILE *output = tmpfile();
    CHECK(output != NULL);
    net_error_t error = {0};
    if (net_download_file(url, output, &error) != 0) {
        fprintf(stderr, "Control request failed: %s: %s\n", path, error.message);
        abort();
    }
    CHECK(fseek(output, 0, SEEK_SET) == 0);
    char text[4096];
    size_t size = fread(text, 1, sizeof(text) - 1, output);
    CHECK(!ferror(output) && feof(output));
    text[size] = '\0';
    CHECK(fclose(output) == 0);
    return file_string_copy(text);
}

static unsigned control_number(const char *base, const char *path) {
    char *text = control(base, path);
    CHECK(text != NULL);
    unsigned result = (unsigned) strtoul(text, NULL, 10);
    free(text);
    return result;
}

static void action(const char *base, const char *path) {
    char *text = control(base, path);
    free(text);
}

static void wait_held(const char *base, unsigned count) {
    for (unsigned attempt = 0; attempt < 2000; attempt++) {
        char *text = control(base, "/control/metrics");
        unsigned max_jobs, max_ranges, held;
        CHECK(sscanf(text, "%u %u %u", &max_jobs, &max_ranges, &held) == 3);
        free(text);
        CHECK(max_jobs <= 3 && max_ranges <= 30);
        if (held == count) return;
        pause_briefly();
    }
    CHECK(0 && "Timed out waiting for held requests");
}

static downloader_snapshot_t wait_terminal(downloader_t *context, size_t count) {
    for (unsigned attempt = 0; attempt < 3000; attempt++) {
        downloader_snapshot_t snapshot = history(context);
        if (*snapshot.error != '\0') fprintf(stderr, "Scheduler storage error: %s\n", snapshot.error);
        CHECK(*snapshot.error == '\0');
        int terminal = snapshot.count == count && snapshot.active == 0;
        for (size_t i = 0; i < snapshot.count; i++) {
            if (snapshot.records[i].status != DB_COMPLETED && snapshot.records[i].status != DB_FAILED) terminal = 0;
        }
        if (terminal) return snapshot;
        downloader_snapshot_clear(&snapshot);
        pause_briefly();
    }
    CHECK(0 && "Timed out waiting for downloads");
    downloader_snapshot_t empty = {0};
    return empty;
}

static void check_output(const db_record_t *record, int version, int64_t expected) {
    if (record->status != DB_COMPLETED) fprintf(stderr, "Job failed: %s\n", record->error);
    CHECK(record->status == DB_COMPLETED && record->total_size == expected && record->completed_bytes == expected);
    FILE *input = file_open(record->destination, "rb", NULL);
    CHECK(input != NULL);
    unsigned char buffer[65536];
    int64_t offset = 0;
    size_t size;
    while ((size = fread(buffer, 1, sizeof(buffer), input)) != 0) {
        for (size_t i = 0; i < size; i++) CHECK(buffer[i] == (unsigned char) ((offset + (int64_t) i + (version - 1) * 17) % 256));
        offset += (int64_t) size;
    }
    CHECK(!ferror(input) && offset == expected && fclose(input) == 0);
}

static void test_basic(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    const char *paths[] = {"/normal/file.bin", "/weak/weak.bin", "/noetag/plain.bin", "/ignore/ignored.bin",
                           "/unknown/unknown.bin", "/empty/empty.bin", "/normal/file.bin",
                           "/redirect/redirect.bin", "/error/error.bin"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) CHECK(enqueue(context, base, paths[i]) == i + 1);
    downloader_snapshot_t before = history(context);
    CHECK(before.count == 9 && before.active == 0 && !before.queue_running);
    // An unrelated file can appear after reservation. Publication must choose a
    // new name, persist it, and leave this file untouched.
    const char protected_data[] = "user-owned file";
    CHECK(file_write_atomic(before.records[0].destination, protected_data, sizeof(protected_data), NULL) == 0);
    CHECK(control_number(base, "/control/count/normal/file.bin") == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t finished = wait_terminal(context, 9);
    for (size_t i = 0; i < 8; i++) {
        check_output(&finished.records[i], 1, i == 5 ? 0 : DATA_SIZE);
        CHECK(before.records[i].status == DB_QUEUED); // Snapshots do not alias live records.
    }
    CHECK(finished.records[0].worker_count == 10 && finished.records[0].checkpoint_size == PIECE);
    for (size_t i = 1; i < 6; i++) CHECK(finished.records[i].worker_count == 1 && finished.records[i].checkpoint_size == 0);
    CHECK(strcmp(finished.records[0].destination, finished.records[6].destination) != 0);
    CHECK(finished.records[8].status == DB_FAILED && *finished.records[8].error != '\0');
    CHECK(strstr(finished.records[7].effective_url, "/normal/redirected.bin") != NULL);
    unsigned char *protected_read = NULL;
    size_t protected_size;
    CHECK(file_read_all(before.records[0].destination, &protected_read, &protected_size, NULL) == 0);
    CHECK(protected_size == sizeof(protected_data) && memcmp(protected_read, protected_data, protected_size) == 0);
    free(protected_read);
    CHECK(resume_download(context, 1, NULL) == -1);
    downloader_snapshot_clear(&before);
    downloader_snapshot_clear(&finished);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_filenames(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    const char *paths[] = {"/normal/file.zip", "/short-zip", "/short-zip", "/short-dmg",
                           "/explicit.zip", "/short-collision", "/"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) enqueue(context, base, paths[i]);
    char *protected_path = file_join(root, "Downloads-文件/collision.zip");
    CHECK(protected_path && file_write_atomic(protected_path, "keep", 4, NULL) == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t snapshot = wait_terminal(context, 7);
    const char *names[] = {"file.zip", NULL, NULL, "installer.dmg", "explicit.zip", "collision (1).zip", "rootfile.zip"};
    for (size_t i = 0; i < 7; i++) {
        check_output(&snapshot.records[i], 1, DATA_SIZE);
        const char *name = strrchr(snapshot.records[i].destination, '/');
        name = name != NULL ? name + 1 : snapshot.records[i].destination;
#ifdef _WIN32
        const char *backslash = strrchr(name, '\\');
        if (backslash != NULL) name = backslash + 1;
#endif
        if (names[i] != NULL) CHECK(strcmp(name, names[i]) == 0);
        else CHECK(strcmp(name, "resolved.zip") == 0 || strcmp(name, "resolved (1).zip") == 0);
    }
    CHECK(strcmp(snapshot.records[1].destination, snapshot.records[2].destination) != 0);
    // The scheduler must persist the resolved name, including collision suffixes.
    char *saved = file_string_copy(snapshot.records[3].destination);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
    context = open_context(root);
    snapshot = history(context);
    CHECK(saved && strcmp(snapshot.records[3].destination, saved) == 0);
    unsigned char *data = NULL;
    size_t size;
    CHECK(file_read_all(protected_path, &data, &size, NULL) == 0 && size == 4 && memcmp(data, "keep", 4) == 0);
    free(data); free(saved); free(protected_path);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_queue(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    const char *paths[] = {"/gated/a.bin", "/gated/b.bin", "/gated/c.bin", "/gated/d.bin", "/gated/e.bin"};
    for (size_t i = 0; i < 5; i++) enqueue(context, base, paths[i]);
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 30);
    CHECK(control_number(base, "/control/count/gated/d.bin") == 0);
    CHECK(control_number(base, "/control/count/gated/e.bin") == 0);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.active == 3 && snapshot.records[3].status == DB_QUEUED && snapshot.records[4].status == DB_QUEUED);
    downloader_snapshot_clear(&snapshot);
    CHECK(resume_download(context, 1, NULL) == -1);
    // Adding/history remain responsive while all thirty transfers are blocked.
    CHECK(enqueue(context, base, "/gated/f.bin") == 6);
    action(base, "/control/fail/gated/a.bin");
    for (unsigned attempt = 0; control_number(base, "/control/count/gated/d.bin") == 0; attempt++) {
        CHECK(attempt < 2000); pause_briefly();
    }
    wait_held(base, 30);
    CHECK(control_number(base, "/control/count/gated/e.bin") == 0);
    action(base, "/control/release/gated/b.bin");
    for (unsigned attempt = 0; control_number(base, "/control/count/gated/e.bin") == 0; attempt++) {
        CHECK(attempt < 2000); pause_briefly();
    }
    action(base, "/control/release/gated/c.bin");
    for (unsigned attempt = 0; control_number(base, "/control/count/gated/f.bin") == 0; attempt++) {
        CHECK(attempt < 2000); pause_briefly();
    }
    action(base, "/control/release/gated/d.bin");
    action(base, "/control/release/gated/e.bin");
    action(base, "/control/release/gated/f.bin");
    snapshot = wait_terminal(context, 6);
    CHECK(snapshot.records[0].status == DB_FAILED);
    for (size_t i = 1; i < 6; i++) check_output(&snapshot.records[i], 1, DATA_SIZE);
    char *order = control(base, "/control/order");
    char *a = strstr(order, "/gated/a.bin"), *b = strstr(order, "/gated/b.bin"), *c = strstr(order, "/gated/c.bin");
    char *d = strstr(order, "/gated/d.bin"), *e = strstr(order, "/gated/e.bin"), *f = strstr(order, "/gated/f.bin");
    // First three coordinators may probe in any order. The waiting FIFO is strict.
    CHECK(a && b && c && d && e && f && d < e && e < f);
    free(order);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_saved_queue(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    const char *paths[] = {"/gated/saved-a.bin", "/gated/saved-b.bin", "/gated/saved-c.bin", "/gated/saved-d.bin"};
    for (size_t i = 0; i < 4; i++) enqueue(context, base, paths[i]);
    CHECK(downloader_close(context, NULL) == 0);
    // Prepare a failed row, then use the real resume API to move it to the tail.
    char *data = file_join(root, "data");
    db_t *database = NULL;
    CHECK(data && db_open(data, &database, NULL) == 0);
    const db_record_t *saved;
    db_record_t record = {0};
    CHECK(db_get(database, 1, &saved, NULL) == 0 && db_record_copy(&record, saved) == 0);
    record.status = DB_FAILED;
    CHECK(db_update(database, &record, NULL) == 0);
    db_record_clear(&record);
    db_close(database);
    free(data);
    context = open_context(root);
    CHECK(resume_download(context, 1, NULL) == 0);
    CHECK(downloader_close(context, NULL) == 0);
    context = open_context(root);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.active == 0 && !snapshot.queue_running && snapshot.records[0].queue_order == 5);
    downloader_snapshot_clear(&snapshot);
    for (size_t i = 0; i < 4; i++) {
        char count[256];
        snprintf(count, sizeof(count), "/control/count%s", paths[i]);
        CHECK(control_number(base, count) == 0);
    }
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 30);
    CHECK(control_number(base, "/control/count/gated/saved-a.bin") == 0);
    action(base, "/control/release/gated/saved-b.bin");
    for (unsigned attempt = 0; control_number(base, "/control/count/gated/saved-a.bin") == 0; attempt++) {
        CHECK(attempt < 2000); pause_briefly();
    }
    action(base, "/control/release/gated/saved-a.bin");
    action(base, "/control/release/gated/saved-c.bin");
    action(base, "/control/release/gated/saved-d.bin");
    snapshot = wait_terminal(context, 4);
    for (size_t i = 0; i < 4; i++) check_output(&snapshot.records[i], 1, DATA_SIZE);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void create_paused(const char *base, const char *root, const char *route) {
    downloader_t *context = open_context(root);
    enqueue(context, base, route);
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.records[0].completed_bytes >= 10 * PIECE);
    downloader_snapshot_clear(&snapshot);
    char command[256];
    snprintf(command, sizeof(command), "/control/release-after%s", route);
    // The server releases current requests shortly after close has requested pause.
    action(base, command);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_pause(const char *base, const char *root, int changed) {
    const char *route = changed ? "/pause/changed.bin" : "/pause/resume.bin";
    create_paused(base, root, route);
    downloader_t *context = open_context(root);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.count == 1 && snapshot.active == 0 && !snapshot.queue_running);
    CHECK(snapshot.records[0].status == DB_PAUSED && snapshot.records[0].generation == 1);
    CHECK(snapshot.records[0].completed_bytes == 20 * PIECE);
    downloader_snapshot_clear(&snapshot);
    char count_path[256];
    snprintf(count_path, sizeof(count_path), "/control/range-count%s/0/65535", route);
    CHECK(control_number(base, count_path) == 1);
    if (changed) {
        action(base, "/control/change/pause/changed.bin");
        CHECK(resume_download(context, 1, NULL) == 0);
    }
    CHECK(downloader_start_queue(context, NULL) == 0);
    snapshot = wait_terminal(context, 1);
    check_output(&snapshot.records[0], changed ? 2 : 1, DATA_SIZE);
    CHECK(snapshot.records[0].generation == (uint64_t) (changed ? 2 : 1));
    CHECK(control_number(base, count_path) == (unsigned) (changed ? 2 : 1));
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_changing(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    enqueue(context, base, "/changing/mid.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t snapshot = wait_terminal(context, 1);
    CHECK(snapshot.records[0].status == DB_FAILED && snapshot.records[0].completed_bytes == 0);
    CHECK(file_exists(snapshot.records[0].destination, NULL) == 0);
    downloader_snapshot_clear(&snapshot);
    CHECK(resume_download(context, 1, NULL) == 0);
    snapshot = wait_terminal(context, 1);
    check_output(&snapshot.records[0], 2, DATA_SIZE);
    CHECK(snapshot.records[0].generation == 2);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void crash_child(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    enqueue(context, base, "/crash/recover.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.records[0].completed_bytes == 10 * PIECE);
    downloader_snapshot_clear(&snapshot);
    puts("CHECKPOINT_READY");
    fflush(stdout);
    for (;;) pause_briefly();
}

static void recover_child(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    downloader_snapshot_t snapshot = history(context);
    CHECK(snapshot.count == 1 && snapshot.records[0].status == DB_FAILED && !snapshot.queue_running);
    CHECK(strstr(snapshot.records[0].error, "Interrupted") != NULL);
    downloader_snapshot_clear(&snapshot);
    CHECK(control_number(base, "/control/range-count/crash/recover.bin/0/65535") == 1);
    CHECK(resume_download(context, 1, NULL) == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    snapshot = wait_terminal(context, 1);
    check_output(&snapshot.records[0], 1, DATA_SIZE);
    CHECK(control_number(base, "/control/range-count/crash/recover.bin/0/65535") == 1);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_publication(const char *base, const char *root) {
    char *data = file_join(root, "data"), *downloads = file_join(root, "Downloads-文件");
    CHECK(data && downloads && file_make_dirs(downloads, NULL) == 0);
    db_t *database = NULL;
    CHECK(db_open(data, &database, NULL) == 0);
    unsigned char bytes[64];
    for (size_t i = 0; i < sizeof(bytes); i++) bytes[i] = (unsigned char) i;
    for (uint64_t id = 1; id <= 2; id++) {
        char relative[128], url[512], name[64];
        snprintf(relative, sizeof(relative), "partials/%" PRIu64 "/1", id);
        char *directory = file_join(data, relative);
        char *ready = directory != NULL ? file_join(directory, "ready.bin") : NULL;
        snprintf(name, sizeof(name), "published-%" PRIu64 ".bin", id);
        char *destination = file_join(downloads, name);
        CHECK(directory && ready && destination && file_make_dirs(directory, NULL) == 0);
        CHECK(file_write_atomic(ready, bytes, sizeof(bytes), NULL) == 0);
        if (id == 1) CHECK(file_copy(ready, destination, NULL) == 0);
        snprintf(url, sizeof(url), "%s/must-not-contact/%s", base, name);
        db_record_t record = {0};
        record.id = id; record.queue_order = id; record.url = url; record.effective_url = "";
        record.destination = destination; record.etag = ""; record.error = "";
        record.status = DB_ONGOING; record.generation = 1; record.total_size = 64;
        record.worker_count = 1; record.completed_bytes = 64;
        CHECK(db_insert(database, &record, NULL) == 0);
        free(directory); free(ready); free(destination);
    }
    db_close(database);
    free(data); free(downloads);
    downloader_t *context = open_context(root);
    CHECK(resume_download(context, 1, NULL) == 0 && resume_download(context, 2, NULL) == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t snapshot = wait_terminal(context, 2);
    for (size_t i = 0; i < 2; i++) check_output(&snapshot.records[i], 1, 64);
    CHECK(control_number(base, "/control/count/must-not-contact/published-1.bin") == 0);
    CHECK(control_number(base, "/control/count/must-not-contact/published-2.bin") == 0);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_storage_failure(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    enqueue(context, base, "/gated/storage.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    char *blocked = file_join(root, "data/downloads.csv.tmp");
    CHECK(blocked && file_make_dirs(blocked, NULL) == 0);
    action(base, "/control/release/gated/storage.bin");
    int failed = 0;
    for (unsigned attempt = 0; attempt < 2000; attempt++) {
        downloader_snapshot_t snapshot = history(context);
        failed = *snapshot.error != '\0';
        downloader_snapshot_clear(&snapshot);
        if (failed) break;
        pause_briefly();
    }
    CHECK(failed && downloader_close(context, NULL) == -1);
    CHECK(file_remove_tree(blocked, NULL) == 0);
    free(blocked);
    context = open_context(root);
    CHECK(resume_download(context, 1, NULL) == 0 && downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t snapshot = wait_terminal(context, 1);
    check_output(&snapshot.records[0], 1, DATA_SIZE);
    CHECK(control_number(base, "/control/range-count/gated/storage.bin/0/65535") == 1);
    downloader_snapshot_clear(&snapshot);
    CHECK(downloader_close(context, NULL) == 0);
}

// All action scenarios inject an executor. No test invokes a native opener or
// power command. The mutex also makes clock advances deterministic under TSan.
typedef struct {
    thread_sync_t *sync;
    uint64_t now;
    size_t count;
    action_t actions[32];
    char *paths[32];
    int reject;
    int hold_open;
    int open_released;
    char *csv;
} fake_actions_t;

static uint64_t fake_clock(void *argument) {
    fake_actions_t *fake = argument;
    thread_sync_lock(fake->sync);
    uint64_t now = fake->now;
    thread_sync_unlock(fake->sync);
    return now;
}

static int fake_executor(void *argument, action_t action_kind, const char *path, actions_error_t *error) {
    fake_actions_t *fake = argument;
    if (action_kind == ACTION_OPEN_FILE) {
        CHECK(file_is_absolute(path));
        int64_t size;
        CHECK(file_size(path, &size, NULL) == 0 && size == DATA_SIZE);
        unsigned char *csv = NULL;
        size_t length;
        CHECK(file_read_all(fake->csv, &csv, &length, NULL) == 0);
        // The actual final path and completed status must already be durable.
        char *row = strstr((char *) csv, path);
        CHECK(row != NULL && strncmp(row + strlen(path), "\",\"completed\"", 13) == 0);
        free(csv);
    } else CHECK(path == NULL);
    thread_sync_lock(fake->sync);
    CHECK(fake->count < 32);
    fake->actions[fake->count] = action_kind;
    fake->paths[fake->count] = path != NULL ? file_string_copy(path) : NULL;
    fake->count++;
    int reject = fake->reject;
    while (action_kind == ACTION_OPEN_FILE && fake->hold_open && !fake->open_released)
        thread_sync_wait(fake->sync);
    thread_sync_unlock(fake->sync);
    if (reject && error != NULL) snprintf(error->message, sizeof(error->message), "Fake OS authorization rejected the action.");
    return reject ? -1 : 0;
}

static void init_fake(fake_actions_t *fake, const char *root) {
    memset(fake, 0, sizeof(*fake));
    fake->sync = thread_sync_create();
    fake->now = 1000;
    fake->csv = file_join(root, "data/downloads.csv");
    CHECK(fake->sync && fake->csv);
}

static void clear_fake(fake_actions_t *fake) {
    for (size_t i = 0; i < fake->count; i++) free(fake->paths[i]);
    free(fake->csv);
    thread_sync_destroy(fake->sync);
}

static size_t action_count(fake_actions_t *fake) {
    thread_sync_lock(fake->sync);
    size_t count = fake->count;
    thread_sync_unlock(fake->sync);
    return count;
}

static void advance_clock(fake_actions_t *fake, uint64_t elapsed) {
    thread_sync_lock(fake->sync);
    fake->now += elapsed;
    thread_sync_unlock(fake->sync);
}

static void wait_actions(fake_actions_t *fake, size_t count) {
    for (unsigned i = 0; i < 500 && action_count(fake) < count; i++) pause_briefly();
    CHECK(action_count(fake) == count);
}

static downloader_t* open_fake(const char *root, const char *override, fake_actions_t *fake) {
    char *data = file_join(root, "data");
    downloader_config_t config = {data, override, PIECE};
    downloader_services_t services = {{fake_executor, fake}, fake_clock, fake};
    downloader_t *context = NULL;
    downloader_error_t error = {0};
    int result = downloader_open_with_services(&config, &services, &context, &error);
    if (result != 0) fprintf(stderr, "Open failed: %s\n", error.message);
    CHECK(result == 0);
    free(data);
    return context;
}

static void preferences(downloader_t *context, const char *directory, completion_action_t action_kind) {
    settings_t settings = {file_string_copy(directory), action_kind};
    downloader_error_t error = {0};
    if (downloader_update_settings(context, &settings, &error) != 0) {
        fprintf(stderr, "Settings update failed: %s\n", error.message);
        CHECK(0);
    }
    settings_clear(&settings);
}

static downloader_snapshot_t wait_countdown(downloader_t *context) {
    for (unsigned i = 0; i < 1000; i++) {
        downloader_snapshot_t state = history(context);
        if (state.countdown_ms >= 0) return state;
        downloader_snapshot_clear(&state);
        pause_briefly();
    }
    CHECK(0 && "No power countdown");
    downloader_snapshot_t empty = {0};
    return empty;
}

static void wait_notice(downloader_t *context, downloader_notice_kind_t kind) {
    for (unsigned i = 0; i < 1000; i++) {
        downloader_notice_t notice;
        while (downloader_next_notice(context, &notice, NULL) == 1)
            if (notice.kind == kind) return;
        pause_briefly();
    }
    CHECK(0 && "Missing action notification");
}

static void test_action_directories(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *a = file_join(root, "A-文件"), *b = file_join(root, "B"), *c = file_join(root, "C"),
         *d = file_join(root, "D"), *e = file_join(root, "E");
    CHECK(a && b && c && d && e);
    downloader_t *context = open_fake(root, a, &fake);
    // A CLI override wins over saved settings, but saves still persist for later.
    preferences(context, b, SETTINGS_ACTION_NONE);
    enqueue(context, base, "/short-gated-collision");
    preferences(context, c, SETTINGS_ACTION_NONE);
    enqueue(context, base, "/gated/retry.bin");
    settings_t saved = {0};
    char *override = NULL;
    CHECK(downloader_get_settings(context, &saved, &override, NULL) == 0);
    CHECK(strcmp(saved.download_directory, c) == 0 && strcmp(override, a) == 0);
    settings_clear(&saved); free(override);
    CHECK(downloader_close(context, NULL) == 0);
    context = open_fake(root, NULL, &fake);
    enqueue(context, base, "/normal/new.bin");
    preferences(context, d, SETTINGS_ACTION_NONE);
    enqueue(context, base, "/normal/latest.bin");
    downloader_snapshot_t state = history(context);
    const char *expected[] = {a, a, c, d};
    for (size_t i = 0; i < 4; i++) {
        char *parent = file_parent(state.records[i].destination);
        CHECK(parent && strcmp(parent, expected[i]) == 0);
        free(parent);
    }
    downloader_snapshot_clear(&state);
    char *collision = file_join(a, "collision.zip");
    CHECK(collision && file_write_atomic(collision, "keep", 4, NULL) == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 20);
    // A change during an active download affects its future completion event.
    preferences(context, e, SETTINGS_ACTION_OPEN_FILE);
    action(base, "/control/fail/gated/retry.bin");
    action(base, "/control/release/gated/collision.zip");
    state = wait_terminal(context, 4);
    CHECK(state.records[1].status == DB_FAILED);
    for (size_t i = 0; i < 4; i++) {
        char *parent = file_parent(state.records[i].destination);
        CHECK(parent && strcmp(parent, expected[i]) == 0);
        free(parent);
    }
    CHECK(strstr(state.records[0].destination, "collision (1).zip") != NULL);
    char *first_path = file_string_copy(state.records[0].destination);
    CHECK(first_path != NULL);
    // Only the completion events after selecting Open file trigger actions;
    // fast jobs may have completed before the setting change.
    size_t already_completed = 0;
    downloader_notice_t notice;
    while (downloader_next_notice(context, &notice, NULL) == 1)
        if (notice.kind == DOWNLOAD_NOTICE_COMPLETED) already_completed++;
    CHECK(already_completed == 3);
    downloader_snapshot_clear(&state);
    action(base, "/control/clear-failure/gated/retry.bin");
    CHECK(resume_download(context, 2, NULL) == 0);
    state = wait_terminal(context, 4);
    check_output(&state.records[1], 1, DATA_SIZE);
    char *parent = file_parent(state.records[1].destination);
    CHECK(parent && strcmp(parent, a) == 0);
    free(parent);
    char *retry_path = file_string_copy(state.records[1].destination);
    downloader_snapshot_clear(&state);
    // This action is certain to happen after the setting change and must use A.
    int found = 0;
    for (unsigned i = 0; i < 1000 && !found; i++) {
        thread_sync_lock(fake.sync);
        for (size_t j = 0; j < fake.count; j++)
            if (fake.paths[j] && strcmp(fake.paths[j], retry_path) == 0) found = 1;
        thread_sync_unlock(fake.sync);
        if (!found) pause_briefly();
    }
    CHECK(found);
    thread_sync_lock(fake.sync);
    size_t first_count = 0, retry_count = 0;
    for (size_t i = 0; i < fake.count; i++) {
        if (fake.paths[i] && strcmp(fake.paths[i], first_path) == 0) first_count++;
        if (fake.paths[i] && strcmp(fake.paths[i], retry_path) == 0) retry_count++;
    }
    thread_sync_unlock(fake.sync);
    CHECK(first_count == 1 && retry_count == 1);
    free(first_path);
    CHECK(downloader_close(context, NULL) == 0);
    size_t before = action_count(&fake);
    context = open_fake(root, NULL, &fake);
    CHECK(downloader_get_settings(context, &saved, &override, NULL) == 0);
    CHECK(strcmp(saved.download_directory, e) == 0 && saved.completion_action == SETTINGS_ACTION_OPEN_FILE && *override == 0);
    settings_clear(&saved); free(override);
    state = history(context);
    CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == before);
    free(retry_path); free(collision);
    free(a); free(b); free(c); free(d); free(e);
    clear_fake(&fake);
}

static void test_power_success(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_RESTART);
    CHECK(downloader_arm_power(context, NULL) == -1);
    enqueue(context, base, "/gated/power.bin");
    enqueue(context, base, "/normal/second.bin");
    CHECK(downloader_arm_power(context, NULL) == 0);
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    // Work added during the run joins it, and needs renewed explicit arming.
    enqueue(context, base, "/normal/third.bin");
    downloader_snapshot_t state = history(context);
    CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    CHECK(downloader_arm_power(context, NULL) == 0);
    action(base, "/control/release/gated/power.bin");
    state = wait_terminal(context, 3);
    for (size_t i = 0; i < 3; i++) check_output(&state.records[i], 1, DATA_SIZE);
    downloader_snapshot_clear(&state);
    state = wait_countdown(context);
    CHECK(state.countdown_ms == 60000 && state.armed_action == SETTINGS_ACTION_RESTART);
    downloader_snapshot_clear(&state);
    CHECK(action_count(&fake) == 0);
    advance_clock(&fake, 59999);
    // No further commands: expiry must be serviced by a timed scheduler wait.
    for (unsigned i = 0; i < 20; i++) pause_briefly();
    CHECK(action_count(&fake) == 0);
    advance_clock(&fake, 1);
    wait_actions(&fake, 1);
    wait_notice(context, DOWNLOAD_NOTICE_ACTION_ACCEPTED);
    CHECK(fake.actions[0] == ACTION_RESTART);
    state = history(context);
    CHECK(!state.queue_running && state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    advance_clock(&fake, 100000);
    for (unsigned i = 0; i < 20; i++) pause_briefly();
    CHECK(action_count(&fake) == 1);
    // A rejected power request is consumed once. The file remains completed.
    thread_sync_lock(fake.sync); fake.reject = 1; thread_sync_unlock(fake.sync);
    preferences(context, directory, SETTINGS_ACTION_SHUTDOWN);
    enqueue(context, base, "/normal/rejected.bin");
    CHECK(downloader_arm_power(context, NULL) == 0 && downloader_start_queue(context, NULL) == 0);
    state = wait_terminal(context, 4); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    advance_clock(&fake, 60000);
    wait_actions(&fake, 2);
    wait_notice(context, DOWNLOAD_NOTICE_ACTION_FAILED);
    state = history(context);
    CHECK(state.records[3].status == DB_COMPLETED && state.armed_action == SETTINGS_ACTION_NONE);
    downloader_snapshot_clear(&state);
    CHECK(fake.actions[1] == ACTION_SHUTDOWN);
    advance_clock(&fake, 60000);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 2);
    context = open_fake(root, directory, &fake);
    state = history(context);
    CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1 && !state.queue_running);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 2);
    clear_fake(&fake); free(directory);
}

static void test_power_cancel(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_SHUTDOWN);
    enqueue(context, base, "/normal/cancel.bin");
    CHECK(downloader_arm_power(context, NULL) == 0 && downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t state = wait_terminal(context, 1); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    CHECK(downloader_cancel_power(context, NULL) == 0);
    advance_clock(&fake, 60000);
    state = history(context);
    CHECK(state.countdown_ms == -1 && state.armed_action == SETTINGS_ACTION_NONE);
    downloader_snapshot_clear(&state);
    enqueue(context, base, "/gated/new.bin");
    wait_held(base, 10);
    CHECK(downloader_arm_power(context, NULL) == 0);
    action(base, "/control/release/gated/new.bin");
    state = wait_terminal(context, 2); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    // New work cancels a pending countdown before taking another slot.
    enqueue(context, base, "/gated/newer.bin");
    wait_held(base, 10);
    state = history(context);
    CHECK(state.countdown_ms == -1 && state.armed_action == SETTINGS_ACTION_NONE);
    downloader_snapshot_clear(&state);
    CHECK(downloader_arm_power(context, NULL) == 0);
    preferences(context, directory, SETTINGS_ACTION_RESTART);
    state = history(context);
    CHECK(state.armed_action == SETTINGS_ACTION_NONE);
    downloader_snapshot_clear(&state);
    action(base, "/control/release/gated/newer.bin");
    state = wait_terminal(context, 3); downloader_snapshot_clear(&state);
    CHECK(action_count(&fake) == 0);
    enqueue(context, base, "/gated/settings-cancel.bin");
    wait_held(base, 10);
    CHECK(downloader_arm_power(context, NULL) == 0);
    action(base, "/control/release/gated/settings-cancel.bin");
    state = wait_terminal(context, 4); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    preferences(context, directory, SETTINGS_ACTION_RESTART);
    state = history(context);
    CHECK(state.countdown_ms == -1 && state.armed_action == SETTINGS_ACTION_NONE);
    downloader_snapshot_clear(&state);
    advance_clock(&fake, 60000);
    CHECK(action_count(&fake) == 0);
    // Closing during a later countdown suppresses expiry and startup is disarmed.
    enqueue(context, base, "/gated/closing.bin");
    wait_held(base, 10);
    CHECK(downloader_arm_power(context, NULL) == 0);
    action(base, "/control/release/gated/closing.bin");
    state = wait_terminal(context, 5); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0);
    advance_clock(&fake, 60000);
    context = open_fake(root, directory, &fake);
    state = history(context);
    CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 0);
    clear_fake(&fake); free(directory);
}

static void test_action_failure(const char *base, const char *root, int storage_error) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_SHUTDOWN);
    enqueue(context, base, "/gated/failure.bin");
    if (!storage_error) enqueue(context, base, "/normal/good.bin");
    CHECK(downloader_arm_power(context, NULL) == 0 && downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    char *blocked = file_join(root, "data/downloads.csv.tmp");
    if (storage_error) CHECK(file_make_dirs(blocked, NULL) == 0);
    action(base, storage_error ? "/control/release/gated/failure.bin" : "/control/fail/gated/failure.bin");
    downloader_snapshot_t state = {0};
    for (unsigned i = 0; i < 1000; i++) {
        state = history(context);
        if ((storage_error && *state.error != 0) || (!storage_error && state.active == 0)) break;
        downloader_snapshot_clear(&state);
        CHECK(i != 999); pause_briefly();
    }
    CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    if (!storage_error) CHECK(state.records[0].status == DB_FAILED && state.records[1].status == DB_COMPLETED);
    downloader_snapshot_clear(&state);
    if (!storage_error) {
        // Historical failed jobs are excluded from a later successful period.
        // Retrying one during its countdown cancels that countdown immediately.
        enqueue(context, base, "/gated/later.bin");
        wait_held(base, 10);
        CHECK(downloader_arm_power(context, NULL) == 0);
        action(base, "/control/release/gated/later.bin");
        state = wait_terminal(context, 3); downloader_snapshot_clear(&state);
        state = wait_countdown(context); downloader_snapshot_clear(&state);
        CHECK(resume_download(context, 1, NULL) == 0);
        state = wait_terminal(context, 3);
        CHECK(state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
        downloader_snapshot_clear(&state);
    }
    advance_clock(&fake, 120000);
    CHECK(downloader_close(context, NULL) == (storage_error ? -1 : 0));
    CHECK(action_count(&fake) == 0);
    if (storage_error) CHECK(file_remove_tree(blocked, NULL) == 0);
    free(blocked); free(directory); clear_fake(&fake);
}

static void test_settings_failure(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_OPEN_FILE);
    thread_sync_lock(fake.sync); fake.reject = 1; thread_sync_unlock(fake.sync);
    enqueue(context, base, "/normal/open-error.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    downloader_snapshot_t state = wait_terminal(context, 1);
    check_output(&state.records[0], 1, DATA_SIZE);
    downloader_snapshot_clear(&state);
    wait_actions(&fake, 1);
    wait_notice(context, DOWNLOAD_NOTICE_ACTION_FAILED);
    char *blocked = file_join(root, "data/settings.ini.tmp");
    CHECK(file_make_dirs(blocked, NULL) == 0);
    settings_t update = {file_join(root, "Changed"), SETTINGS_ACTION_RESTART};
    CHECK(downloader_update_settings(context, &update, NULL) == -1);
    settings_t settings = {0}; char *override = NULL;
    CHECK(downloader_get_settings(context, &settings, &override, NULL) == 0);
    CHECK(settings.completion_action == SETTINGS_ACTION_OPEN_FILE && strcmp(settings.download_directory, directory) == 0);
    settings_clear(&settings); free(override);
    CHECK(file_remove_tree(blocked, NULL) == 0);
    settings_t invalid = {(char *) "relative/path", SETTINGS_ACTION_NONE};
    CHECK(downloader_update_settings(context, &invalid, NULL) == -1);
    CHECK(downloader_get_settings(context, &settings, &override, NULL) == 0);
    CHECK(settings.completion_action == SETTINGS_ACTION_OPEN_FILE && strcmp(settings.download_directory, directory) == 0);
    settings_clear(&settings); free(override);
    // Closing finishes a request already in progress, but never opens its output.
    enqueue(context, base, "/ignore/close.bin");
    // This endpoint gates a full stream after its metadata probe.
    for (unsigned i = 0; control_number(base, "/control/count/ignore/close.bin") < 2; i++) {
        CHECK(i < 1000); pause_briefly();
    }
    action(base, "/control/release-after/ignore/close.bin");
    CHECK(downloader_close(context, NULL) == 0);
    CHECK(action_count(&fake) == 1);
    char *settings_path = file_join(root, "data/settings.ini");
    const char invalid_text[] = "version=999\n";
    CHECK(file_write_atomic(settings_path, invalid_text, sizeof(invalid_text) - 1, NULL) == 0);
    downloader_config_t config = {file_parent(fake.csv), directory, PIECE};
    downloader_services_t services = {{fake_executor, &fake}, fake_clock, &fake};
    context = NULL;
    downloader_error_t detail = {0};
    CHECK(downloader_open_with_services(&config, &services, &context, &detail) == -1 && context == NULL);
    CHECK(strstr(detail.message, "preserved") != NULL);
    free((char *) config.data_directory);
    unsigned char *text = NULL; size_t length;
    CHECK(file_read_all(settings_path, &text, &length, NULL) == 0 && length == sizeof(invalid_text) - 1);
    CHECK(memcmp(text, invalid_text, length) == 0);
    free(text); free(settings_path);
    settings_clear(&update);
    free(blocked); free(directory); clear_fake(&fake);
}

static void test_pending_power_cancel(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    fake.hold_open = 1;
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_OPEN_FILE);
    enqueue(context, base, "/normal/blocked-opener.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    wait_actions(&fake, 1);
    // The executor is deliberately blocked. The scheduler and menu APIs must
    // still work, and a power request queued behind it must remain cancellable.
    preferences(context, directory, SETTINGS_ACTION_SHUTDOWN);
    enqueue(context, base, "/gated/pending-power.bin");
    wait_held(base, 10);
    CHECK(downloader_arm_power(context, NULL) == 0);
    action(base, "/control/release/gated/pending-power.bin");
    downloader_snapshot_t state = wait_terminal(context, 2); downloader_snapshot_clear(&state);
    state = wait_countdown(context); downloader_snapshot_clear(&state);
    advance_clock(&fake, 60000);
    for (unsigned i = 0; i < 1000; i++) {
        state = history(context);
        int expired = state.countdown_ms < 0 && !state.queue_running;
        downloader_snapshot_clear(&state);
        if (expired) break;
        CHECK(i != 999); pause_briefly();
    }
    CHECK(action_count(&fake) == 1);
    CHECK(downloader_cancel_power(context, NULL) == 0);
    wait_notice(context, DOWNLOAD_NOTICE_DISARMED);
    thread_sync_lock(fake.sync);
    fake.open_released = 1;
    thread_sync_broadcast(fake.sync);
    thread_sync_unlock(fake.sync);
    for (unsigned i = 0; i < 1000; i++) {
        state = history(context);
        size_t pending = state.pending_actions;
        downloader_snapshot_clear(&state);
        if (pending == 0) break;
        CHECK(i != 999); pause_briefly();
    }
    CHECK(action_count(&fake) == 1);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 1);
    free(directory); clear_fake(&fake);
}

static void test_power_pause(const char *base, const char *root) {
    fake_actions_t fake;
    init_fake(&fake, root);
    char *directory = file_join(root, "Downloads");
    downloader_t *context = open_fake(root, directory, &fake);
    preferences(context, directory, SETTINGS_ACTION_RESTART);
    enqueue(context, base, "/pause/power-pause.bin");
    CHECK(downloader_arm_power(context, NULL) == 0 && downloader_start_queue(context, NULL) == 0);
    wait_held(base, 10);
    action(base, "/control/release-after/pause/power-pause.bin");
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 0);
    advance_clock(&fake, 60000);
    context = open_fake(root, directory, &fake);
    downloader_snapshot_t state = history(context);
    CHECK(state.records[0].status == DB_PAUSED && state.armed_action == SETTINGS_ACTION_NONE && state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    CHECK(downloader_start_queue(context, NULL) == 0);
    state = wait_terminal(context, 1);
    check_output(&state.records[0], 1, DATA_SIZE);
    CHECK(state.countdown_ms == -1);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0 && action_count(&fake) == 0);
    free(directory); clear_fake(&fake);
}

static void test_progress_resume(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    enqueue(context, base, "/slow/resume-telemetry.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    int receiving = 0;
    for (unsigned i = 0; i < 1000 && !receiving; i++) {
        downloader_snapshot_t state = history(context);
        receiving = state.progress_count && state.progress[0].received_bytes > 0;
        downloader_snapshot_clear(&state);
        if (!receiving) pause_briefly();
    }
    CHECK(receiving && downloader_close(context, NULL) == 0);
    context = open_context(root);
    downloader_snapshot_t state = history(context);
    CHECK(state.records[0].status == DB_PAUSED);
    int64_t saved = state.records[0].completed_bytes;
    CHECK(saved > 0 && saved < DATA_SIZE);
    downloader_snapshot_clear(&state);
    CHECK(downloader_start_queue(context, NULL) == 0);
    int resumed = 0;
    for (unsigned i = 0; i < 1000 && !resumed; i++) {
        state = history(context);
        if (state.progress_count && state.progress[0].phase == DOWNLOAD_TRANSFERRING) {
            downloader_progress_t *p = &state.progress[0];
            CHECK(p->live_bytes == saved + p->received_bytes);
            if (p->received_bytes > 0) resumed = 1;
        }
        downloader_snapshot_clear(&state);
        if (!resumed) pause_briefly();
    }
    CHECK(resumed);
    state = wait_terminal(context, 1);
    CHECK(state.progress_count == 0);
    check_output(&state.records[0], 1, DATA_SIZE);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0);
}

static void test_progress(const char *base, const char *root) {
    downloader_t *context = open_context(root);
    enqueue(context, base, "/slow/parallel-a.bin");
    enqueue(context, base, "/slow/parallel-b.bin");
    enqueue(context, base, "/unknown/slow-stream.bin");
    CHECK(downloader_start_queue(context, NULL) == 0);
    int parallel = 0, unknown = 0, ahead = 0;
    int64_t last[3] = {0};
    for (unsigned tick = 0; tick < 2000 && !(parallel && unknown && ahead); tick++) {
        downloader_snapshot_t state = history(context);
        CHECK(state.progress_count <= DOWNLOAD_ACTIVE_LIMIT);
        for (size_t i = 0; i < state.progress_count; i++) {
            downloader_progress_t *p = &state.progress[i];
            CHECK(p->id >= 1 && p->id <= 3 && p->attempt > 0 && p->sample_ms > 0);
            CHECK(p->received_bytes >= last[p->id - 1]); last[p->id - 1] = p->received_bytes;
            CHECK(p->live_bytes >= p->received_bytes && p->live_bytes <= DATA_SIZE);
            db_record_t *r = &state.records[p->id - 1];
            if (p->phase == DOWNLOAD_TRANSFERRING && p->live_bytes > r->completed_bytes) ahead = 1;
            if (p->id <= 2 && p->workers == 10 && p->received_bytes > 0 && p->live_bytes < DATA_SIZE) parallel = 1;
            if (p->id == 3 && p->workers == 1 && p->received_bytes > 0 && r->total_size == -1) unknown = 1;
        }
        downloader_snapshot_clear(&state);
        pause_briefly();
    }
    CHECK(parallel && unknown && ahead);
    downloader_snapshot_t state = wait_terminal(context, 3);
    CHECK(state.progress_count == 0);
    for (size_t i = 0; i < 3; i++) check_output(&state.records[i], 1, DATA_SIZE);
    downloader_snapshot_clear(&state);
    CHECK(downloader_close(context, NULL) == 0);
}

int main(int argc, char **argv) {
    CHECK(argc == 4);
    const char *mode = argv[1], *base = argv[2], *root = argv[3];
    if (strcmp(mode, "progress-resume") == 0) test_progress_resume(base, root);
    else if (strcmp(mode, "progress") == 0) test_progress(base, root);
    else if (strcmp(mode, "basic") == 0) test_basic(base, root);
    else if (strcmp(mode, "filenames") == 0) test_filenames(base, root);
    else if (strcmp(mode, "queue") == 0) test_queue(base, root);
    else if (strcmp(mode, "saved-queue") == 0) test_saved_queue(base, root);
    else if (strcmp(mode, "pause") == 0) test_pause(base, root, 0);
    else if (strcmp(mode, "changed") == 0) test_pause(base, root, 1);
    else if (strcmp(mode, "changing") == 0) test_changing(base, root);
    else if (strcmp(mode, "crash") == 0) crash_child(base, root);
    else if (strcmp(mode, "recover") == 0) recover_child(base, root);
    else if (strcmp(mode, "publication") == 0) test_publication(base, root);
    else if (strcmp(mode, "storage-failure") == 0) test_storage_failure(base, root);
    else if (strcmp(mode, "action-directories") == 0) test_action_directories(base, root);
    else if (strcmp(mode, "power-success") == 0) test_power_success(base, root);
    else if (strcmp(mode, "power-cancel") == 0) test_power_cancel(base, root);
    else if (strcmp(mode, "action-failure") == 0) test_action_failure(base, root, 0);
    else if (strcmp(mode, "action-storage") == 0) test_action_failure(base, root, 1);
    else if (strcmp(mode, "settings-failure") == 0) test_settings_failure(base, root);
    else if (strcmp(mode, "pending-power-cancel") == 0) test_pending_power_cancel(base, root);
    else if (strcmp(mode, "power-pause") == 0) test_power_pause(base, root);
    else CHECK(0 && "Unknown test mode");
    printf("Downloader scenario passed: %s\n", mode);
    return 0;
}
