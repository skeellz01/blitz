#include "hash.h"
#include "db.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)

static void test_hashes(const char *root) {
    CHECK(file_make_dirs(root, NULL) == 0);
    char *path = file_join(root, "piece.bin");
    char digest[65];
    CHECK(path && file_write_atomic(path, "abc", 3, NULL) == 0);
    CHECK(hash_checkpoint_save(path, 0, 2, digest, NULL) == 0);
    CHECK(strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    CHECK(hash_checkpoint_check(path, 0, 2, digest, NULL) == 1);
    CHECK(hash_checkpoint_check(path, 1, 3, digest, NULL) == 0);
    CHECK(file_write_atomic(path, "abd", 3, NULL) == 0);
    CHECK(hash_checkpoint_check(path, 0, 2, digest, NULL) == 0); // Same length, different bytes.
    FILE *assembly = tmpfile(); CHECK(assembly != NULL);
    CHECK(hash_checkpoint_append(assembly, path, 0, 2, NULL) == -1);
    CHECK(fclose(assembly) == 0);
    CHECK(file_write_atomic(path, "", 0, NULL) == 0 && hash_sha256_file(path, digest, NULL) == 0);
    CHECK(strcmp(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    CHECK(hash_sha256_base64("ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=", 44, digest) == 0);
    CHECK(strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    CHECK(hash_sha256_base64("ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa1=", 44, digest) == -1);
    CHECK(hash_sha256_base64("bad", 3, digest) == -1);
    free(path);
}

static const char legacy[] =
    "\"version\",\"id\",\"queue_order\",\"url\",\"effective_url\",\"destination\",\"status\",\"total_size\",\"worker_count\",\"checkpoint_size\",\"generation\",\"completed_bytes\",\"etag\",\"error\",\"created_at\",\"updated_at\"\r\n"
    "\"1\",\"1\",\"1\",\"https://example.com/a\",\"\",\"/test/a\",\"paused\",\"-1\",\"0\",\"0\",\"0\",\"0\",\"\",\"\",\"1\",\"1\"\r\n";

static void test_migration(const char *root) {
    char *directory = file_join(root, "migration");
    char *csv = file_join(directory, "downloads.csv");
    char *backup = file_join(directory, "downloads.csv.v1.bak");
    CHECK(directory && csv && backup && file_make_dirs(directory, NULL) == 0);
    CHECK(file_write_atomic(csv, legacy, sizeof(legacy) - 1, NULL) == 0);
    db_t *db = NULL;
    CHECK(db_open(directory, &db, NULL) == 0 && db_count(db) == 1);
    CHECK(db_at(db, 0)->issue == DB_ISSUE_NONE && db_at(db, 0)->status == DB_PAUSED);
    db_close(db);
    unsigned char *contents = NULL; size_t size;
    CHECK(file_read_all(backup, &contents, &size, NULL) == 0);
    CHECK(size == sizeof(legacy) - 1 && memcmp(contents, legacy, size) == 0);
    free(contents);
    CHECK(db_open(directory, &db, NULL) == 0 && db_count(db) == 1);
    db_record_t record = {0}; CHECK(db_record_copy(&record, db_at(db, 0)) == 0);
    record.status = DB_NEEDS_ATTENTION; record.issue = DB_ISSUE_SOURCE_CHANGED; record.issue_revision = 9;
    free(record.candidate_url); record.candidate_url = file_string_copy("https://example.com/new,\"file\"");
    CHECK(db_update(db, &record, NULL) == 0); db_record_clear(&record); db_close(db);
    CHECK(db_open(directory, &db, NULL) == 0);
    CHECK(db_at(db, 0)->status == DB_NEEDS_ATTENTION && db_at(db, 0)->issue_revision == 9);
    CHECK(strcmp(db_at(db, 0)->candidate_url, "https://example.com/new,\"file\"") == 0);
    db_close(db);
    // A blocked atomic replacement leaves the original legacy file readable.
    CHECK(file_write_atomic(csv, legacy, sizeof(legacy) - 1, NULL) == 0);
    char *blocked = file_join(directory, "downloads.csv.tmp");
    CHECK(blocked && file_make_dirs(blocked, NULL) == 0);
    CHECK(db_open(directory, &db, NULL) == -1 && db == NULL);
    CHECK(file_read_all(csv, &contents, &size, NULL) == 0);
    CHECK(size == sizeof(legacy) - 1 && memcmp(contents, legacy, size) == 0); free(contents);
    CHECK(file_remove_tree(blocked, NULL) == 0 && db_open(directory, &db, NULL) == 0);
    db_close(db);
    free(blocked); free(directory); free(csv); free(backup);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    CHECK(file_remove_tree(argv[1], NULL) == 0);
    test_hashes(argv[1]); test_migration(argv[1]);
    puts("SHA-256 integrity, range-bound sidecars and durable history migration passed.");
    return 0;
}
