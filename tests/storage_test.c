#include "db.h"
#include "downloader.h"
#include "file.h"
#include "thread.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)

static void test_partitions(void) {
    const int64_t sizes[] = {1, 2, 9, 10, 11, 99, 100, 101, 1024LL * 1024 * 1024, INT64_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int64_t size = sizes[i], previous = 0, smallest = INT64_MAX, largest = 0;
        unsigned workers = (unsigned) (size < 10 ? size : 10);
        for (unsigned j = 0; j < workers; j++) {
            int64_t start, end;
            CHECK(downloader_partition(size, workers, j, &start, &end) == 0);
            CHECK(start == previous && end >= start && end < size);
            int64_t length = end - start + 1;
            if (length < smallest) smallest = length;
            if (length > largest) largest = length;
            previous = end + 1;
        }
        CHECK(previous == size && largest - smallest <= 1);
    }
    int64_t start, end;
    CHECK(downloader_partition(0, 1, 0, &start, &end) == -1);
    CHECK(downloader_partition(10, 11, 0, &start, &end) == -1);
    CHECK(downloader_partition(9, 10, 0, &start, &end) == -1);
    CHECK(downloader_partition(10, 10, 10, &start, &end) == -1);
}

typedef struct { thread_sync_t *sync; int arrived; int released; } handshake_t;
static void wait_task(void *argument) {
    handshake_t *state = argument;
    thread_sync_lock(state->sync);
    state->arrived = 1;
    thread_sync_broadcast(state->sync);
    while (!state->released) thread_sync_wait(state->sync);
    thread_sync_unlock(state->sync);
}

static void test_sync(void) {
    handshake_t state = {0};
    state.sync = thread_sync_create();
    thread_pool_t *pool = thread_pool_create(1);
    CHECK(state.sync != NULL && pool != NULL);
    CHECK(thread_pool_submit(pool, wait_task, &state) == 0);
    thread_sync_lock(state.sync);
    while (!state.arrived) thread_sync_wait(state.sync);
    state.released = 1;
    thread_sync_broadcast(state.sync);
    thread_sync_unlock(state.sync);
    thread_pool_destroy(pool);
    thread_sync_destroy(state.sync);
}

static void test_files(const char *root) {
    file_error_t error = {0};
    char *directory = file_join(root, "unicode-文件");
    CHECK(directory != NULL && file_make_dirs(directory, &error) == 0);
    char *a = file_join(directory, "first.bin"), *b = file_join(directory, "second.bin");
    char *joined = file_join(directory, "joined.bin"), *published = file_join(directory, "published.bin");
    CHECK(a && b && joined && published);
    const unsigned char bytes[] = {0, 255, 1, 0, 128, '\n'};
    CHECK(file_write_atomic(a, bytes, sizeof(bytes), &error) == 0);
    unsigned char *read = NULL;
    size_t size = 0;
    CHECK(file_read_all(a, &read, &size, &error) == 0);
    CHECK(size == sizeof(bytes) && memcmp(read, bytes, size) == 0 && read[size] == 0);
    free(read);
    CHECK(file_copy(a, b, &error) == 0 && file_compare(a, b, &error) == 1);
    FILE *output = file_open(joined, "wb", &error);
    CHECK(output && file_append(output, a, &error) == 0 && file_append(output, b, &error) == 0);
    CHECK(file_sync(output, &error) == 0 && fclose(output) == 0);
    int64_t length;
    CHECK(file_size(joined, &length, &error) == 0 && length == 2 * (int64_t) sizeof(bytes));
    CHECK(file_copy(a, published, &error) == 0);
    CHECK(file_publish(b, published, &error) == 1);
    CHECK(file_compare(a, b, &error) == 1 && file_compare(a, published, &error) == 1);
    CHECK(file_remove(published, &error) == 0 && file_publish(b, published, &error) == 0);
    CHECK(file_exists(b, &error) == 0 && file_compare(a, published, &error) == 1);
    CHECK(file_size(b, &length, &error) == 1);
    char *name = file_download_name("https://example.com/a%2Fb%00%22.zip?ignored/name");
    CHECK(name && strcmp(name, "a_b__.zip") == 0);
    free(name);
    name = file_download_name("https://example.com/CON.txt");
    CHECK(name && strcmp(name, "_CON.txt") == 0);
    char *numbered = file_numbered_name(name, 12);
    CHECK(numbered && strcmp(numbered, "_CON (12).txt") == 0);
    free(numbered);
    free(name);
    name = file_download_name("https://example.com/?token=filename");
    CHECK(name && strcmp(name, "download.bin") == 0);
    free(name);
    const char *originals[] = {"https://example.com/file.zip?token=1", "https://example.com/short-link",
                               "https://example.com/", "https://example.com/download.bin", "https://example.com/plain"};
    const char *resolved[] = {"https://cdn.example.com/download", "https://cdn.example.com/installer.dmg",
                              "https://cdn.example.com/file.zip", "https://cdn.example.com/file.zip", "https://cdn.example.com/other"};
    const char *expected[] = {"file.zip", "installer.dmg", "file.zip", "download.bin", "plain"};
    for (size_t i = 0; i < sizeof(originals) / sizeof(originals[0]); i++) {
        name = file_download_name_resolved(originals[i], resolved[i]);
        CHECK(name && strcmp(name, expected[i]) == 0);
        free(name);
    }
    free(directory); free(a); free(b); free(joined); free(published);
}

static void test_database(const char *root) {
    char *directory = file_join(root, "history");
    CHECK(directory != NULL);
    db_t *database = NULL, *second = NULL;
    db_error_t error = {0};
    CHECK(db_open(directory, &database, &error) == 0);
    CHECK(db_open(directory, &second, &error) == -1 && second == NULL);
    CHECK(db_count(database) == 0);
    db_record_t record = {0};
    record.id = 1; record.queue_order = 1;
    record.url = "http://example.com/a,\"b\"\r\n文件";
    record.effective_url = "http://example.com/resolved";
    record.destination = "/test/文件,\"quoted\".bin";
    record.etag = "\"v1\"";
    record.error = "Network error, retry\nnext time\r\nwith \"quotes\"";
    record.status = DB_FAILED;
    record.total_size = 100;
    record.worker_count = 10;
    record.checkpoint_size = 4;
    record.generation = 1;
    record.completed_bytes = 12;
    record.created_at = 123; record.updated_at = 456;
    CHECK(db_insert(database, &record, &error) == 0);
    CHECK(db_insert(database, &record, &error) == -1);
    const db_record_t *saved = NULL;
    CHECK(db_get(database, 99, &saved, &error) == 1 && saved == NULL);
    uint64_t id, order;
    CHECK(db_next_numbers(database, &id, &order, &error) == 0 && id == 2 && order == 2);
    db_close(database);
    CHECK(db_open(directory, &database, &error) == 0);
    CHECK(db_get(database, 1, &saved, &error) == 0);
    CHECK(strcmp(saved->url, record.url) == 0 && strcmp(saved->error, record.error) == 0 &&
          strcmp(saved->destination, record.destination) == 0 && saved->completed_bytes == 12);

    db_record_t completed = record;
    completed.id = completed.queue_order = 2; completed.status = DB_COMPLETED;
    completed.completed_bytes = completed.total_size;
    CHECK(db_insert(database, &completed, &error) == 0);
    char *csv = file_join(directory, "downloads.csv");
    char *blocked = file_join(directory, "downloads.csv.tmp");
    CHECK(csv && blocked);
    file_error_t file_error = {0};
    unsigned char *original = NULL;
    size_t original_size;
    CHECK(file_read_all(csv, &original, &original_size, &file_error) == 0);
    CHECK(file_make_dirs(blocked, &file_error) == 0);
    record.completed_bytes = 20;
    CHECK(db_update(database, &record, &error) == -1);
    CHECK(db_get(database, 1, &saved, &error) == 0 && saved->completed_bytes == 12);
    size_t cleared = 99;
    CHECK(db_clear_completed(database, &cleared, &error) == -1 && cleared == 0);
    CHECK(db_get(database, 1, &saved, &error) == 0 && saved->status == DB_FAILED);
    CHECK(db_get(database, 2, &saved, &error) == 0 && saved->status == DB_COMPLETED);
    unsigned char *unchanged = NULL;
    size_t unchanged_size;
    CHECK(file_read_all(csv, &unchanged, &unchanged_size, &file_error) == 0);
    CHECK(unchanged_size == original_size && memcmp(unchanged, original, original_size) == 0);
    free(unchanged);
    CHECK(file_remove_tree(blocked, &file_error) == 0);
    record.id = record.queue_order = 3; record.status = DB_ONGOING;
    CHECK(db_insert(database, &record, &error) == 0);
    CHECK(db_clear_completed(database, &cleared, &error) == 0 && cleared == 1);
    CHECK(db_get(database, 3, &saved, &error) == 0 && saved->status == DB_ONGOING);
    CHECK(db_clear_completed(database, &cleared, &error) == 0 && cleared == 0);
    db_close(database);
    CHECK(db_open(directory, &database, &error) == 0);
    CHECK(db_get(database, 1, &saved, &error) == 0 && saved->status == DB_FAILED);
    CHECK(db_get(database, 2, &saved, &error) == 0 && saved->status == DB_CLEARED);
    CHECK(db_next_numbers(database, &id, &order, &error) == 0 && id == 4 && order == 4);
    db_close(database);

    // Unknown schemas and truncated quoted records must never be reset to empty.
    char *version = strstr((char *) original, "\"3\",\"1\",\"1\"");
    CHECK(version != NULL);
    version[1] = '9';
    CHECK(file_write_atomic(csv, original, original_size, &file_error) == 0);
    CHECK(db_open(directory, &database, &error) == -1 && database == NULL);
    CHECK(file_read_all(csv, &unchanged, &unchanged_size, &file_error) == 0);
    CHECK(unchanged_size == original_size && memcmp(unchanged, original, original_size) == 0);
    free(unchanged);
    CHECK(file_write_atomic(csv, "\"unterminated", 13, &file_error) == 0);
    CHECK(db_open(directory, &database, &error) == -1);
    free(original); free(csv); free(blocked); free(directory);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    CHECK(file_remove_tree(argv[1], NULL) == 0);
    CHECK(file_make_dirs(argv[1], NULL) == 0);
    test_partitions();
    test_sync();
    test_files(argv[1]);
    test_database(argv[1]);
    CHECK(file_remove_tree(argv[1], NULL) == 0);
    puts("Storage, partition, and synchronization tests passed.");
    return 0;
}
