//
// Created by Usman Yusuf on 20/10/2026.
//

#include "db.h"
#include "file.h"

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

static const char *columns[] = {
    "version", "id", "queue_order", "url", "effective_url", "destination", "status",
    "total_size", "worker_count", "checkpoint_size", "generation", "completed_bytes",
    "etag", "error", "created_at", "updated_at"
};
#define COLUMN_COUNT (sizeof(columns) / sizeof(columns[0]))

static int fail(db_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

const char* db_status_name(db_status_t status) {
    static const char *names[] = {"queued", "ongoing", "paused", "completed", "failed"};
    return status >= DB_QUEUED && status <= DB_FAILED ? names[status] : "invalid";
}

void db_record_clear(db_record_t *record) {
    if (record == NULL) return;
    free(record->url);
    free(record->effective_url);
    free(record->destination);
    free(record->etag);
    free(record->error);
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
    if (copy.url == NULL || copy.effective_url == NULL || copy.destination == NULL ||
        copy.etag == NULL || copy.error == NULL) {
        db_record_clear(&copy);
        return -1;
    }
    *destination = copy;
    return 0;
}

static int valid_record(const db_record_t *record) {
    return record != NULL && record->id != 0 && record->queue_order != 0 &&
           record->url != NULL && *record->url != '\0' && record->effective_url != NULL &&
           record->destination != NULL && *record->destination != '\0' &&
           record->etag != NULL && record->error != NULL &&
           record->status >= DB_QUEUED && record->status <= DB_FAILED &&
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
        char numbers[10][32];
        snprintf(numbers[0], 32, "%" PRIu64, record->id);
        snprintf(numbers[1], 32, "%" PRIu64, record->queue_order);
        snprintf(numbers[2], 32, "%" PRId64, record->total_size);
        snprintf(numbers[3], 32, "%u", record->worker_count);
        snprintf(numbers[4], 32, "%" PRId64, record->checkpoint_size);
        snprintf(numbers[5], 32, "%" PRIu64, record->generation);
        snprintf(numbers[6], 32, "%" PRId64, record->completed_bytes);
        snprintf(numbers[7], 32, "%" PRId64, record->created_at);
        snprintf(numbers[8], 32, "%" PRId64, record->updated_at);
        const char *fields[] = {"1", numbers[0], numbers[1], record->url, record->effective_url,
            record->destination, db_status_name(record->status), numbers[2], numbers[3], numbers[4],
            numbers[5], numbers[6], record->etag, record->error, numbers[7], numbers[8]};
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

static int decode_record(char **fields, db_record_t *record) {
    uint64_t workers;
    if (strcmp(fields[0], "1") != 0 || unsigned_number(fields[1], &record->id) != 0 ||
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
    for (int status = DB_QUEUED; status <= DB_FAILED; status++) {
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
    return found && valid_record(record) ? 0 : -1;
}

static int load(db_t *database, db_error_t *error) {
    unsigned char *bytes = NULL;
    size_t size = 0;
    file_error_t file_error = {0};
    if (file_read_all(database->path, &bytes, &size, &file_error) != 0) return fail(error, file_error.message);
    if (size == 0 || memchr(bytes, '\0', size) != NULL) { free(bytes); return fail(error, "CSV history is empty or contains null bytes."); }
    const char *cursor = (const char *) bytes, *end = cursor + size;
    size_t row = 0;
    int result = 0;
    while (cursor != end && result == 0) {
        char *fields[COLUMN_COUNT];
        memset(fields, 0, sizeof(fields));
        for (size_t i = 0; i < COLUMN_COUNT; i++) {
            int row_end = 0;
            if (read_field(&cursor, end, &fields[i], &row_end) != 0 || row_end != (i + 1 == COLUMN_COUNT)) {
                result = -1;
                break;
            }
        }
        if (result == 0 && row == 0) {
            for (size_t i = 0; i < COLUMN_COUNT; i++) if (strcmp(fields[i], columns[i]) != 0) result = -1;
        } else if (result == 0) {
            db_record_t record = {0};
            if (decode_record(fields, &record) != 0) result = -1;
            for (size_t i = 0; i < database->count && result == 0; i++) {
                if (database->records[i].id == record.id || database->records[i].queue_order == record.queue_order) result = -1;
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
