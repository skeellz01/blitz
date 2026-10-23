// History is a durable snapshot, not a live view of worker memory. Mutations
// replace the complete CSV before becoming visible through the in-memory records.
//
// Created by Usman Yusuf on 20/10/2026.
//

#include "db.h"
#include "file.h"
#include "hash.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

struct db {
    char *path;
    file_lock_t *lock;
    db_record_t *records;
    size_t count;
};

// Column order is part of the on-disk schema. Legacy decoders accept known
// prefixes explicitly; reordered or unknown headers must not be guessed.
static const char *columns[] = {
    "version", "id", "queue_order", "url", "effective_url", "destination", "status",
    "total_size", "worker_count", "checkpoint_size", "generation", "completed_bytes",
    "etag", "error", "created_at", "updated_at", "expected_sha256", "actual_sha256",
    "issue", "issue_revision", "candidate_url", "candidate_effective_url", "candidate_etag",
    "candidate_sha256", "candidate_size", "candidate_ranges", "recovery",
    "browser_request", "browser_handoff", "browser_auto_start"
};
#define COLUMN_COUNT (sizeof(columns) / sizeof(columns[0]))

static int fail(db_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

const char* db_status_name(db_status_t status) {
    static const char *names[] = {"queued", "ongoing", "paused", "completed", "failed", "needs_attention", "canceled", "cleared"};
    return status >= DB_QUEUED && status <= DB_CLEARED ? names[status] : "invalid";
}

const char* db_issue_name(db_issue_t issue) {
    static const char *names[] = {"None", "File changed", "Cannot verify original file", "Checksum mismatch"};
    return issue >= DB_ISSUE_NONE && issue <= DB_ISSUE_CHECKSUM_MISMATCH ? names[issue] : "Invalid issue";
}

void db_record_clear(db_record_t *record) {
    if (record == NULL) return;
    free(record->url);
    free(record->effective_url);
    free(record->destination);
    free(record->etag);
    free(record->error);
    free(record->candidate_url);
    free(record->candidate_effective_url);
    free(record->candidate_etag);
    memset(record, 0, sizeof(*record));
}

int db_record_copy(db_record_t *destination, const db_record_t *source) {
    if (destination == NULL || source == NULL || destination == source) return -1;
    db_record_t copy = *source;
    copy.url = file_string_copy(source->url);
    copy.effective_url = file_string_copy(source->effective_url);
    copy.destination = file_string_copy(source->destination);
    copy.etag = file_string_copy(source->etag);
    copy.error = file_string_copy(source->error);
    copy.candidate_url = file_string_copy(source->candidate_url != NULL ? source->candidate_url : "");
    copy.candidate_effective_url = file_string_copy(source->candidate_effective_url != NULL ? source->candidate_effective_url : "");
    copy.candidate_etag = file_string_copy(source->candidate_etag != NULL ? source->candidate_etag : "");
    if (copy.url == NULL || copy.effective_url == NULL || copy.destination == NULL ||
        copy.etag == NULL || copy.error == NULL || copy.candidate_url == NULL ||
        copy.candidate_effective_url == NULL || copy.candidate_etag == NULL) {
        db_record_clear(&copy);
        return -1;
    }
    *destination = copy;
    return 0;
}

// Validate combinations as well as scalar ranges. For example, a completed
// record needs a durable generation and byte count, and browser flags need a token.
static int valid_record(const db_record_t *record) {
    return record != NULL && record->id != 0 && record->queue_order != 0 &&
           record->browser_handoff >= DB_BROWSER_NONE && record->browser_handoff <= DB_BROWSER_ABORTED &&
           (record->browser_auto_start == 0 || record->browser_auto_start == 1) &&
           ((record->browser_handoff == 0 && !*record->browser_request && !record->browser_auto_start) ||
            (record->browser_handoff != 0 && *record->browser_request)) &&
           record->url != NULL && *record->url != '\0' && record->effective_url != NULL &&
           record->destination != NULL && *record->destination != '\0' &&
           record->etag != NULL && record->error != NULL &&
           record->status >= DB_QUEUED && record->status <= DB_CLEARED &&
           record->issue >= DB_ISSUE_NONE && record->issue <= DB_ISSUE_CHECKSUM_MISMATCH &&
           record->recovery >= DB_RECOVERY_NONE && record->recovery <= DB_RECOVERY_RESTART &&
           record->candidate_size >= -1 && (record->candidate_ranges == 0 || record->candidate_ranges == 1) &&
           (!*record->expected_sha256 || hash_sha256_valid(record->expected_sha256)) &&
           (!*record->actual_sha256 || hash_sha256_valid(record->actual_sha256)) &&
           (!*record->candidate_sha256 || hash_sha256_valid(record->candidate_sha256)) &&
           ((record->status != DB_NEEDS_ATTENTION && (record->status != DB_CANCELED || record->issue == DB_ISSUE_NONE)) ||
            (record->issue != DB_ISSUE_NONE && record->issue_revision > 0)) &&
           record->total_size >= -1 && record->worker_count <= 10 &&
           record->checkpoint_size >= 0 && record->checkpoint_size <= 4 * 1024 * 1024 &&
           record->completed_bytes >= 0 &&
           (record->total_size != -1 || record->completed_bytes == 0) &&
           (record->total_size < 0 || record->completed_bytes <= record->total_size) &&
           (record->status != DB_COMPLETED || (record->total_size >= 0 &&
            record->completed_bytes == record->total_size && record->generation > 0)) &&
           record->created_at >= 0 && record->updated_at >= 0 &&
           (record->checkpoint_size == 0 || (record->total_size > 0 && record->worker_count > 0 &&
            record->worker_count <= record->total_size && record->generation > 0 &&
            record->etag[0] == '"' && *record->effective_url != '\0'));
}

typedef struct {
    char *data;
    size_t size;
    size_t capacity;
} buffer_t;

static int append(buffer_t *buffer, char character) {
    if (buffer->size == buffer->capacity) {
        if (buffer->capacity > SIZE_MAX / 2) return -1;
        size_t capacity = buffer->capacity == 0 ? 128 : buffer->capacity * 2;
        char *data = realloc(buffer->data, capacity);
        if (data == NULL) return -1;
        buffer->data = data;
        buffer->capacity = capacity;
    }
    buffer->data[buffer->size++] = character;
    return 0;
}

static int write_field(buffer_t *buffer, const char *text, char delimiter) {
    if (append(buffer, '"') != 0) return -1;
    if (text == NULL) text = "";
    while (*text != '\0') {
        if (*text == '"' && append(buffer, '"') != 0) return -1;
        if (append(buffer, *text++) != 0) return -1;
    }
    if (append(buffer, '"') != 0) return -1;
    if (delimiter == '\n' && append(buffer, '\r') != 0) return -1;
    return append(buffer, delimiter);
}

static int save(db_t *database, db_error_t *error) {
    buffer_t buffer = {0};
    for (size_t i = 0; i < COLUMN_COUNT; i++) {
        if (write_field(&buffer, columns[i], i + 1 == COLUMN_COUNT ? '\n' : ',') != 0) goto memory_error;
    }
    for (size_t i = 0; i < database->count; i++) {
        const db_record_t *record = &database->records[i];
        char numbers[16][32];
        snprintf(numbers[0], 32, "%" PRIu64, record->id);
        snprintf(numbers[1], 32, "%" PRIu64, record->queue_order);
        snprintf(numbers[2], 32, "%" PRId64, record->total_size);
        snprintf(numbers[3], 32, "%u", record->worker_count);
        snprintf(numbers[4], 32, "%" PRId64, record->checkpoint_size);
        snprintf(numbers[5], 32, "%" PRIu64, record->generation);
        snprintf(numbers[6], 32, "%" PRId64, record->completed_bytes);
        snprintf(numbers[7], 32, "%" PRId64, record->created_at);
        snprintf(numbers[8], 32, "%" PRId64, record->updated_at);
        snprintf(numbers[9], 32, "%d", (int) record->issue);
        snprintf(numbers[10], 32, "%" PRIu64, record->issue_revision);
        snprintf(numbers[11], 32, "%" PRId64, record->candidate_size);
        snprintf(numbers[12], 32, "%d", record->candidate_ranges);
        snprintf(numbers[13], 32, "%d", (int) record->recovery);
        snprintf(numbers[14], 32, "%u", record->browser_handoff);
        snprintf(numbers[15], 32, "%d", record->browser_auto_start);
        const char *fields[] = {"3", numbers[0], numbers[1], record->url, record->effective_url,
            record->destination, db_status_name(record->status), numbers[2], numbers[3], numbers[4],
            numbers[5], numbers[6], record->etag, record->error, numbers[7], numbers[8],
            record->expected_sha256, record->actual_sha256, numbers[9], numbers[10],
            record->candidate_url, record->candidate_effective_url, record->candidate_etag,
            record->candidate_sha256, numbers[11], numbers[12], numbers[13],
            record->browser_request, numbers[14], numbers[15]};
        for (size_t j = 0; j < COLUMN_COUNT; j++) {
            if (write_field(&buffer, fields[j], j + 1 == COLUMN_COUNT ? '\n' : ',') != 0) goto memory_error;
        }
    }
    file_error_t file_error = {0};
    int result = file_write_atomic(database->path, buffer.data, buffer.size, &file_error);
    free(buffer.data);
    return result == 0 ? 0 : fail(error, file_error.message);
memory_error:
    free(buffer.data);
    return fail(error, "Unable to allocate CSV snapshot.");
}

// Parse a field without splitting on newlines inside quoted text. The parser
// accepts LF and CRLF but rejects stray quotes and unterminated quoted fields.
static int read_field(const char **cursor, const char *end, char **text, int *row_end) {
    buffer_t buffer = {0};
    const char *position = *cursor;
    int quoted = position != end && *position == '"';
    int closed = !quoted;
    if (quoted) position++;
    while (position != end) {
        char character = *position;
        if (quoted && !closed) {
            position++;
            if (character == '"') {
                if (position != end && *position == '"') position++;
                else { closed = 1; break; }
            }
            if (append(&buffer, character) != 0) goto failed;
        } else {
            if (character == ',' || character == '\r' || character == '\n') break;
            if (character == '"' || append(&buffer, character) != 0) goto failed;
            position++;
        }
    }
    if (!closed || append(&buffer, '\0') != 0) goto failed;
    *row_end = 1;
    if (position != end) {
        if (*position == ',') { *row_end = 0; position++; }
        else if (*position == '\n') position++;
        else if (*position == '\r' && end - position >= 2 && position[1] == '\n') position += 2;
        else goto failed;
    }
    *cursor = position;
    *text = buffer.data;
    return 0;
failed:
    free(buffer.data);
    return -1;
}

static int unsigned_number(const char *text, uint64_t *value) {
    if (*text == '\0') return -1;
    uint64_t number = 0;
    while (*text != '\0') {
        if (*text < '0' || *text > '9' || number > (UINT64_MAX - (unsigned) (*text - '0')) / 10) return -1;
        number = number * 10 + (unsigned) (*text++ - '0');
    }
    *value = number;
    return 0;
}

static int signed_number(const char *text, int64_t *value) {
    uint64_t magnitude;
    int negative = *text == '-';
    if (unsigned_number(text + negative, &magnitude) != 0 || magnitude > (uint64_t) INT64_MAX + (unsigned) negative) return -1;
    *value = negative ? (magnitude == (uint64_t) INT64_MAX + 1 ? INT64_MIN : -(int64_t) magnitude) : (int64_t) magnitude;
    return 0;
}

static int decode_record(char **fields, size_t count, db_record_t *record) {
    uint64_t workers;
    if (strcmp(fields[0], count == 16 ? "1" : count == 27 ? "2" : "3") != 0 || unsigned_number(fields[1], &record->id) != 0 ||
        unsigned_number(fields[2], &record->queue_order) != 0 ||
        signed_number(fields[7], &record->total_size) != 0 ||
        unsigned_number(fields[8], &workers) != 0 || workers > 10 ||
        signed_number(fields[9], &record->checkpoint_size) != 0 ||
        unsigned_number(fields[10], &record->generation) != 0 ||
        signed_number(fields[11], &record->completed_bytes) != 0 ||
        signed_number(fields[14], &record->created_at) != 0 ||
        signed_number(fields[15], &record->updated_at) != 0) return -1;
    record->worker_count = (unsigned) workers;
    int found = 0;
    for (int status = DB_QUEUED; status <= DB_CLEARED; status++) {
        if (strcmp(fields[6], db_status_name((db_status_t) status)) == 0) {
            record->status = (db_status_t) status;
            found = 1;
        }
    }
    record->url = fields[3];
    record->effective_url = fields[4];
    record->destination = fields[5];
    record->etag = fields[12];
    record->error = fields[13];
    if (count != 16) {
        uint64_t issue, ranges, recovery;
        if (strlen(fields[16]) > 64 || strlen(fields[17]) > 64 || strlen(fields[23]) > 64 ||
            unsigned_number(fields[18], &issue) != 0 || issue > DB_ISSUE_CHECKSUM_MISMATCH ||
            unsigned_number(fields[19], &record->issue_revision) != 0 ||
            signed_number(fields[24], &record->candidate_size) != 0 ||
            unsigned_number(fields[25], &ranges) != 0 || ranges > 1 ||
            unsigned_number(fields[26], &recovery) != 0 || recovery > DB_RECOVERY_RESTART) return -1;
        strcpy(record->expected_sha256, fields[16]); strcpy(record->actual_sha256, fields[17]);
        strcpy(record->candidate_sha256, fields[23]);
        record->issue = (db_issue_t) issue; record->candidate_ranges = (int) ranges;
        record->recovery = (db_recovery_t) recovery;
        record->candidate_url = fields[20]; record->candidate_effective_url = fields[21]; record->candidate_etag = fields[22];
    } else if (record->status > DB_FAILED) return -1;
    if (count == COLUMN_COUNT) {
        uint64_t handoff, automatic;
        if (strlen(fields[27]) > 96 || unsigned_number(fields[28], &handoff) || handoff > 3 ||
            unsigned_number(fields[29], &automatic) || automatic > 1) return -1;
        strcpy(record->browser_request, fields[27]);
        record->browser_handoff = (db_browser_handoff_t) handoff; record->browser_auto_start = (int) automatic;
    }
    return found && valid_record(record) ? 0 : -1;
}

static int load(db_t *database, db_error_t *error) {
    unsigned char *bytes = NULL;
    size_t size = 0;
    file_error_t file_error = {0};
    if (file_read_all(database->path, &bytes, &size, &file_error) != 0) return fail(error, file_error.message);
    if (size == 0 || memchr(bytes, '\0', size) != NULL) { free(bytes); return fail(error, "CSV history is empty or contains null bytes."); }
    const char *cursor = (const char *) bytes, *end = cursor + size;
    size_t row = 0, schema_columns = 0;
    int result = 0;
    while (cursor != end && result == 0) {
        char *fields[COLUMN_COUNT];
        memset(fields, 0, sizeof(fields));
        size_t count = 0;
        int row_end = 0;
        while (count < COLUMN_COUNT && !row_end) {
            if (read_field(&cursor, end, &fields[count], &row_end) != 0) { result = -1; break; }
            count++;
        }
        if (!row_end) result = -1;
        if (result == 0 && row == 0) {
            if (count != 16 && count != 27 && count != COLUMN_COUNT) result = -1;
            for (size_t i = 0; i < count; i++) if (strcmp(fields[i], columns[i]) != 0) result = -1;
            schema_columns = count;
        } else if (result == 0) {
            db_record_t record = {0};
            if (count != schema_columns || decode_record(fields, count, &record) != 0) result = -1;
            for (size_t i = 0; i < database->count && result == 0; i++) {
                if (database->records[i].id == record.id || database->records[i].queue_order == record.queue_order ||
                    (*record.browser_request && !strcmp(database->records[i].browser_request, record.browser_request))) result = -1;
            }
            if (result == 0) {
                db_record_t copy = {0};
                db_record_t *grown = database->count < SIZE_MAX / sizeof(db_record_t) - 1 ?
                                     realloc(database->records, (database->count + 1) * sizeof(db_record_t)) : NULL;
                if (grown == NULL) result = -1;
                else {
                    database->records = grown;
                    if (db_record_copy(&copy, &record) != 0) result = -1;
                    else database->records[database->count++] = copy;
                }
            }
        }
        for (size_t i = 0; i < COLUMN_COUNT; i++) free(fields[i]);
        row++;
    }
    // Validate every legacy row before touching either history file. A synced
    // backup precedes replacement, so a failed migration remains recoverable.
    if (result == 0 && schema_columns != COLUMN_COUNT) {
        char *parent = file_parent(database->path);
        char *backup = parent != NULL ? file_join(parent, schema_columns == 16 ? "downloads.csv.v1.bak" : "downloads.csv.v2.bak") : NULL;
        free(parent);
        int exists = backup != NULL ? file_exists(backup, &file_error) : -1;
        if (exists == 0) result = file_write_atomic(backup, bytes, size, &file_error);
        else if (exists == 1) {
            unsigned char *previous = NULL; size_t previous_size = 0;
            result = file_read_all(backup, &previous, &previous_size, &file_error);
            if (result == 0 && (previous_size != size || memcmp(previous, bytes, size))) result = -1;
            free(previous);
        } else result = -1;
        free(backup);
        if (result == 0) result = save(database, error);
    }
    free(bytes);
    return result == 0 ? 0 : fail(error, "CSV history is malformed, inconsistent, or uses an unsupported schema. Original preserved.");
}

int db_open(const char *directory, db_t **database, db_error_t *error) {
    if (directory == NULL || database == NULL) return fail(error, "Missing database arguments.");
    *database = NULL;
    file_error_t file_error = {0};
    if (file_make_dirs(directory, &file_error) != 0) return fail(error, file_error.message);
    db_t *opened = calloc(1, sizeof(db_t));
    if (opened == NULL) return fail(error, "Unable to allocate database.");
    opened->path = file_join(directory, "downloads.csv");
    char *lock_path = file_join(directory, "history.lock");
    int result = opened->path != NULL && lock_path != NULL ? 0 : fail(error, "Unable to allocate history paths.");
    if (result == 0 && file_lock_open(lock_path, &opened->lock, &file_error) != 0) result = fail(error, file_error.message);
    free(lock_path);
    if (result == 0) {
        int exists = file_exists(opened->path, &file_error);
        if (exists < 0) result = fail(error, file_error.message);
        else result = exists ? load(opened, error) : save(opened, error);
    }
    if (result != 0) { db_close(opened); return -1; }
    *database = opened;
    return 0;
}

void db_close(db_t *database) {
    if (database == NULL) return;
    for (size_t i = 0; i < database->count; i++) db_record_clear(&database->records[i]);
    free(database->records);
    free(database->path);
    file_lock_close(database->lock);
    free(database);
}

size_t db_count(const db_t *database) { return database != NULL ? database->count : 0; }
const db_record_t* db_at(const db_t *database, size_t index) {
    return database != NULL && index < database->count ? &database->records[index] : NULL;
}

int db_get(const db_t *database, uint64_t id, const db_record_t **record, db_error_t *error) {
    if (database == NULL || record == NULL) return fail(error, "Missing lookup arguments.");
    *record = NULL;
    for (size_t i = 0; i < database->count; i++) {
        if (database->records[i].id == id) { *record = &database->records[i]; return 0; }
    }
    return 1;
}

// Hide completed rows rather than deleting them: retained IDs prevent a new
// job from inheriting an older job's checkpoint directory.
int db_clear_completed(db_t *database, size_t *cleared, db_error_t *error) {
    if (cleared != NULL) *cleared = 0;
    if (database == NULL) return fail(error, "A database is required.");
    size_t count = 0;
    for (size_t i = 0; i < database->count; i++)
        if (database->records[i].status == DB_COMPLETED) count++;
    if (count == 0) return 0;
    db_status_t *previous = malloc(database->count * sizeof(*previous));
    if (previous == NULL) return fail(error, "Unable to copy queue state.");
    for (size_t i = 0; i < database->count; i++) {
        previous[i] = database->records[i].status;
        if (previous[i] == DB_COMPLETED) database->records[i].status = DB_CLEARED;
    }
    // Keep the old in-memory state if the atomic history replacement fails.
    // No download files or parts are removed by this list operation.
    int result = save(database, error);
    if (result != 0)
        for (size_t i = 0; i < database->count; i++) database->records[i].status = previous[i];
    else if (cleared != NULL) *cleared = count;
    free(previous);
    return result;
}

int db_next_numbers(const db_t *database, uint64_t *id, uint64_t *order, db_error_t *error) {
    if (database == NULL || id == NULL || order == NULL) return fail(error, "Missing ID output.");
    uint64_t largest_id = 0, largest_order = 0;
    for (size_t i = 0; i < database->count; i++) {
        if (database->records[i].id > largest_id) largest_id = database->records[i].id;
        if (database->records[i].queue_order > largest_order) largest_order = database->records[i].queue_order;
    }
    if (largest_id == UINT64_MAX || largest_order == UINT64_MAX) return fail(error, "Download identifiers are exhausted.");
    *id = largest_id + 1;
    *order = largest_order + 1;
    return 0;
}

// Copy the candidate before appending it. If saving fails, roll back the
// logical row count so no unsaved job remains visible through the database API.
int db_insert(db_t *database, const db_record_t *record, db_error_t *error) {
    if (database == NULL || !valid_record(record)) return fail(error, "Invalid download record.");
    for (size_t i = 0; i < database->count; i++) {
        if (database->records[i].id == record->id || database->records[i].queue_order == record->queue_order) return fail(error, "Duplicate download identifier or queue order.");
    }
    db_record_t copy = {0};
    if (db_record_copy(&copy, record) != 0) return fail(error, "Unable to copy download record.");
    db_record_t *grown = database->count < SIZE_MAX / sizeof(db_record_t) - 1 ?
                         realloc(database->records, (database->count + 1) * sizeof(db_record_t)) : NULL;
    if (grown == NULL) { db_record_clear(&copy); return fail(error, "Unable to grow download history."); }
    database->records = grown;
    database->records[database->count++] = copy;
    if (save(database, error) != 0) {
        db_record_clear(&database->records[--database->count]);
        return -1;
    }
    return 0;
}

// Replacement strings are copied before saving so callers can release their
// records immediately and failed saves do not expose partially updated history.
int db_update(db_t *database, const db_record_t *record, db_error_t *error) {
    if (database == NULL || !valid_record(record)) return fail(error, "Invalid download record.");
    size_t index = database->count;
    for (size_t i = 0; i < database->count; i++) {
        if (database->records[i].id == record->id) index = i;
        else if (database->records[i].queue_order == record->queue_order) return fail(error, "Duplicate queue order.");
    }
    if (index == database->count) return fail(error, "Download ID not found.");
    db_record_t copy = {0};
    if (db_record_copy(&copy, record) != 0) return fail(error, "Unable to copy download record.");
    db_record_t previous = database->records[index];
    database->records[index] = copy;
    if (save(database, error) != 0) {
        database->records[index] = previous;
        db_record_clear(&copy);
        return -1;
    }
    db_record_clear(&previous);
    return 0;
}
