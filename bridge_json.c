// Centralize wire conversions so native-host replies and terminal RPCs agree
// about ownership, field names, and lossless 64-bit values.
#include "bridge_json.h"
#include "file.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

const char *bj_string(const cJSON *j, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}
// JavaScript numbers cannot represent every 64-bit ID or byte count. Encode
// integers as decimal strings and reject overflow when decoding them.
void bj_u64(cJSON *j, const char *key, uint64_t v) {
    char text[32];
    snprintf(text, sizeof(text), "%" PRIu64, v);
    cJSON_AddStringToObject(j, key, text);
}
void bj_i64(cJSON *j, const char *key, int64_t v) {
    char text[32];
    snprintf(text, sizeof(text), "%" PRId64, v);
    cJSON_AddStringToObject(j, key, text);
}
int bj_read_u64(const cJSON *j, const char *key, uint64_t *v) {
    const char *p = bj_string(j, key);
    uint64_t n = 0;
    if (!p || !*p)
        return -1;
    while (*p) {
        if (*p < '0' || *p > '9' || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
            return -1;
        n = n * 10 + (unsigned)(*p++ - '0');
    }
    *v = n;
    return 0;
}
int bj_read_i64(const cJSON *j, const char *key, int64_t *v) {
    const char *text = bj_string(j, key);
    if (!text)
        return -1;
    int neg = *text == '-';
    const char *p = text + neg;
    uint64_t n = 0;
    if (!*p)
        return -1;
    while (*p) {
        if (*p < '0' || *p > '9' || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
            return -1;
        n = n * 10 + (unsigned)(*p++ - '0');
    }
    if (n > (uint64_t)INT64_MAX + neg)
        return -1;
    *v = neg ? (n == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)n) : (int64_t)n;
    return 0;
}
// Reject invalid UTF-8, embedded NUL (including escaped NUL), trailing JSON and
// duplicate keys. cJSON itself permits some of these ambiguous wire encodings.
static int valid_tree(const cJSON *j, unsigned depth) {
    if (depth > 48)
        return 0;
    for (const cJSON *a = j->child; a; a = a->next) {
        if (a->string)
            for (const cJSON *b = a->next; b; b = b->next)
                if (b->string && !strcmp(a->string, b->string))
                    return 0;
        if (!valid_tree(a, depth + 1))
            return 0;
    }
    return 1;
}
cJSON *bj_parse(const char *text, size_t size) {
    if (!text || !size || memchr(text, 0, size))
        return NULL;
    for (size_t i = 0; i < size; i++) {
        unsigned char a = (unsigned char)text[i];
        if (a < 0x80)
            continue;
        unsigned n = a >= 0xc2 && a <= 0xdf   ? 1
                     : a >= 0xe0 && a <= 0xef ? 2
                     : a >= 0xf0 && a <= 0xf4 ? 3
                                              : 99;
        if (n == 99 || size - i - 1 < n)
            return NULL;
        unsigned char b = (unsigned char)text[i + 1];
        if ((a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0) || (a == 0xf0 && b < 0x90) ||
            (a == 0xf4 && b >= 0x90))
            return NULL;
        for (unsigned k = 1; k <= n; k++)
            if (((unsigned char)text[i + k] & 0xc0) != 0x80)
                return NULL;
        i += n;
    }
    // Count backslashes to distinguish a literal \\u0000 from a NUL escape.
    for (size_t i = 0; i < size; i++)
        if (text[i] == '\\') {
            size_t start = i;
            while (i < size && text[i] == '\\')
                i++;
            if ((i - start) % 2 && size - i >= 5 && !memcmp(text + i, "u0000", 5))
                return NULL;
        }
    const char *end = NULL;
    cJSON *j = cJSON_ParseWithLengthOpts(text, size, &end, 0);
    if (!j)
        return NULL;
    while (end < text + size && (*end == ' ' || *end == '\n' || *end == '\r' || *end == '\t'))
        end++;
    if (end != text + size || !valid_tree(j, 0)) {
        cJSON_Delete(j);
        return NULL;
    }
    return j;
}

// Keep the record field groups shared by encoder and decoder. Pointer fields
// need owned copies; fixed buffers need bounds checks; numeric fields retain signedness.
#define STR_FIELDS(X)                                                                                        \
    X(url)                                                                                                   \
    X(effective_url) X(destination) X(etag) X(error) X(candidate_url) X(candidate_effective_url)             \
        X(candidate_etag)
#define U_FIELDS(X)                                                                                          \
    X(id)                                                                                                    \
    X(queue_order) X(worker_count) X(generation) X(issue_revision) X(browser_handoff) X(browser_auto_start)
#define I_FIELDS(X)                                                                                          \
    X(total_size) X(checkpoint_size) X(completed_bytes) X(created_at) X(updated_at) X(candidate_size)
#define E_FIELDS(X) X(status) X(issue) X(recovery) X(candidate_ranges)
#define FIX_FIELDS(X) X(expected_sha256) X(actual_sha256) X(candidate_sha256) X(browser_request)
cJSON *bj_record(const db_record_t *r) {
    cJSON *j = cJSON_CreateObject();
#define S(f) cJSON_AddStringToObject(j, #f, r->f ? r->f : "");
    STR_FIELDS(S)
#undef S
#define S(f) cJSON_AddStringToObject(j, #f, r->f);
    FIX_FIELDS(S)
#undef S
#define U(f) bj_u64(j, #f, (uint64_t)r->f);
    U_FIELDS(U)
    E_FIELDS(U)
#undef U
#define I(f) bj_i64(j, #f, r->f);
        I_FIELDS(I)
#undef I
            return j;
}
int bj_read_record(const cJSON *j, db_record_t *r) {
    uint64_t u;
    const char *s;
    if (!cJSON_IsObject(j))
        return -1;
#define S(f)                                                                                                 \
    s = bj_string(j, #f);                                                                                    \
    if (!s || !(r->f = file_string_copy(s)))                                                                 \
        goto bad;
    STR_FIELDS(S)
#undef S
#define S(f)                                                                                                 \
    s = bj_string(j, #f);                                                                                    \
    if (!s || strlen(s) >= sizeof(r->f))                                                                     \
        goto bad;                                                                                            \
    strcpy(r->f, s);
    FIX_FIELDS(S)
#undef S
#define U(f)                                                                                                 \
    if (bj_read_u64(j, #f, &u))                                                                              \
        goto bad;                                                                                            \
    r->f = u;
    U_FIELDS(U)
    E_FIELDS(U)
#undef U
#define I(f)                                                                                                 \
    if (bj_read_i64(j, #f, &r->f))                                                                           \
        goto bad;
        I_FIELDS(I)
#undef I
            return 0;
bad:
    db_record_clear(r);
    return -1;
}
cJSON *bj_settings(const settings_t *s) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "directory", s->download_directory);
    bj_u64(j, "action", s->completion_action);
    return j;
}
int bj_read_settings(const cJSON *j, settings_t *s) {
    uint64_t a;
    const char *dir = bj_string(j, "directory");
    if (!dir || bj_read_u64(j, "action", &a) || a > SETTINGS_ACTION_RESTART)
        return -1;
    s->download_directory = file_string_copy(dir);
    s->completion_action = (completion_action_t)a;
    return s->download_directory ? 0 : -1;
}
cJSON *bj_snapshot(const downloader_snapshot_t *s) {
    cJSON *j = cJSON_CreateObject(), *records = cJSON_AddArrayToObject(j, "records"),
          *progress = cJSON_AddArrayToObject(j, "progress");
    for (size_t i = 0; i < s->count; i++)
        cJSON_AddItemToArray(records, bj_record(&s->records[i]));
    for (size_t i = 0; i < s->progress_count; i++) {
        const downloader_progress_t *p = &s->progress[i];
        cJSON *v = cJSON_CreateObject();
#define U(f) bj_u64(v, #f, p->f);
        U(id)
        U(attempt) U(sample_ms) U(phase) U(workers)
#undef U
        cJSON_AddBoolToObject(v, "pause_requested", p->pause_requested);
        cJSON_AddBoolToObject(v, "cancel_requested", p->cancel_requested);
        bj_i64(v, "live_bytes", p->live_bytes);
        bj_i64(v, "received_bytes", p->received_bytes);
        cJSON_AddItemToArray(progress, v);
    }
#define U(f) bj_u64(j, #f, s->f);
    U(active)
    U(queue_running) U(pending_actions) U(enabled_action)
#undef U
        bj_i64(j, "countdown_ms", s->countdown_ms);
    cJSON_AddStringToObject(j, "error", s->error);
    return j;
}
int bj_read_snapshot(const cJSON *j, downloader_snapshot_t *s) {
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "records"),
                *b = cJSON_GetObjectItemCaseSensitive(j, "progress"), *v;
    uint64_t u;
    const char *err = bj_string(j, "error");
    if (!cJSON_IsArray(a) || !cJSON_IsArray(b) || !err)
        return -1;
    size_t n = (size_t)cJSON_GetArraySize(a), m = (size_t)cJSON_GetArraySize(b);
    s->records = calloc(n ? n : 1, sizeof(*s->records));
    s->progress = calloc(m ? m : 1, sizeof(*s->progress));
    if (!s->records || !s->progress)
        goto bad;
    cJSON_ArrayForEach(v, a) {
        if (bj_read_record(v, &s->records[s->count]))
            goto bad;
        s->count++;
    }
    cJSON_ArrayForEach(v, b) {
        downloader_progress_t *p = &s->progress[s->progress_count++];
        // Older services omit this optional telemetry field; their snapshots
        // remain readable even though they cannot accept the new toggle command.
        p->pause_requested = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v, "pause_requested"));
        p->cancel_requested = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v, "cancel_requested"));
#define U(f)                                                                                                 \
    if (bj_read_u64(v, #f, &u))                                                                              \
        goto bad;                                                                                            \
    p->f = u;
        U(id)
        U(attempt) U(sample_ms) U(phase) U(workers)
#undef U
            if (bj_read_i64(v, "live_bytes", &p->live_bytes) ||
                bj_read_i64(v, "received_bytes", &p->received_bytes)) goto bad;
    }
#define U(f)                                                                                                 \
    if (bj_read_u64(j, #f, &u))                                                                              \
        goto bad;                                                                                            \
    s->f = u;
    U(active)
    U(queue_running) U(pending_actions) U(enabled_action)
#undef U
        if (bj_read_i64(j, "countdown_ms", &s->countdown_ms)) goto bad;
    snprintf(s->error, sizeof(s->error), "%s", err);
    return 0;
bad:
    downloader_snapshot_clear(s);
    return -1;
}
