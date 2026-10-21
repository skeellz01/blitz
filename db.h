//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef BLITZ_DB_H
#define BLITZ_DB_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    DB_QUEUED, DB_ONGOING, DB_PAUSED, DB_COMPLETED, DB_FAILED, DB_NEEDS_ATTENTION, DB_CANCELED,
    DB_CLEARED
} db_status_t;

typedef enum {
    DB_ISSUE_NONE, DB_ISSUE_SOURCE_CHANGED, DB_ISSUE_IDENTITY_UNVERIFIABLE,
    DB_ISSUE_CHECKSUM_MISMATCH
} db_issue_t;
// Handoff ownership is separate from transfer status: a prepared row is held,
// and committing grants auto-start without enabling the manual queue.
typedef enum { DB_BROWSER_NONE, DB_BROWSER_PREPARED, DB_BROWSER_COMMITTED, DB_BROWSER_ABORTED } db_browser_handoff_t;

typedef enum { DB_RECOVERY_NONE, DB_RECOVERY_REPLACE, DB_RECOVERY_RESTART } db_recovery_t;

typedef struct {
    uint64_t id;
    uint64_t queue_order;
    char *url;
    char *effective_url;
    char *destination;
    db_status_t status;
    int64_t total_size;
    unsigned worker_count;
    int64_t checkpoint_size;
    uint64_t generation;
    int64_t completed_bytes;
    char *etag;
    char *error;
    int64_t created_at;
    int64_t updated_at;
    char expected_sha256[65];
    char actual_sha256[65];
    db_issue_t issue;
    uint64_t issue_revision;
    // Original identity stays above; these fields describe the proposed source.
    // Candidate strings may be NULL when there is no pending recovery.
    char *candidate_url;
    char *candidate_effective_url;
    char *candidate_etag;
    char candidate_sha256[65];
    int64_t candidate_size;
    int candidate_ranges;
    db_recovery_t recovery;
    // Browser ownership: 0 ordinary, 1 held, 2 committed, 3 aborted.
    char browser_request[97];
    db_browser_handoff_t browser_handoff;
    int browser_auto_start;

} db_record_t;

typedef struct { char message[256]; } db_error_t;
typedef struct db db_t;

// A database is owned by one thread. Opening holds an exclusive session lock.
// Strings in records are owned; clear copies with db_record_clear().
int db_open(const char *directory, db_t **database, db_error_t *error);
void db_close(db_t *database);
size_t db_count(const db_t *database);
const db_record_t* db_at(const db_t *database, size_t index);
// 0 found, 1 missing, -1 invalid arguments. Borrowed pointers expire on updates.
int db_get(const db_t *database, uint64_t id, const db_record_t **record, db_error_t *error);
int db_insert(db_t *database, const db_record_t *record, db_error_t *error);
int db_update(db_t *database, const db_record_t *record, db_error_t *error);
// Hide completed entries in one durable update. Retain IDs and checkpoint metadata
// so later jobs cannot accidentally inherit an old job's files.
int db_clear_completed(db_t *database, size_t *cleared, db_error_t *error);
int db_next_numbers(const db_t *database, uint64_t *id, uint64_t *order, db_error_t *error);
// destination must be empty (initialize to {0}, or clear it first).
int db_record_copy(db_record_t *destination, const db_record_t *source);
void db_record_clear(db_record_t *record);
const char* db_status_name(db_status_t status);
const char* db_issue_name(db_issue_t issue);

#endif //BLITZ_DB_H
