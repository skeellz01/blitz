// All transfer modes share the same response validator. Headers must establish
// that the body belongs to the requested resource before it can reach an output file.
//
// Created by Usman Yusuf on 20/10/2026.
//

#include "net.h"
#include "hash.h"

#include <curl/curl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    NET_PROBE,
    NET_FULL,
    NET_RANGE
} request_kind_t;

typedef struct {
    long status;
    int64_t length;
    int64_t range_start;
    int64_t range_end;
    int64_t total;
    int has_length;
    int has_range;
    int unsatisfied_range;
    int encoded;
    int headers_done;
    int accepts_body;
    int has_etag;
    char *etag;
    char sha256[65];
    int digest_seen;
} response_t;

typedef struct {
    request_kind_t kind;
    long timeout_ms;
    FILE *output;
    int64_t start;
    int64_t end;
    int64_t expected;
    int64_t received;
    net_progress_fn progress;
    void *progress_argument;
    net_cancel_fn cancel;
    response_t response;
    int probe_stopped;
    int capture_url;
    char *effective_url;
    const char *expected_etag;
    int64_t expected_total;
    const char *expected_sha256;
    int frozen;
    net_error_kind_t failure_kind;
    char failure[256];
    char curl_error[CURL_ERROR_SIZE];
} request_t;

// Written only by the controlling thread, before or after all worker requests.
static int net_initialized;

static void clear_error(net_error_t *error) {
    if (error != NULL) {
        error->kind = NET_ERROR_OTHER;
        error->http_status = 0;
        error->message[0] = '\0';
    }
}

static int report_error(net_error_t *error, long status, const char *message) {
    if (error != NULL) {
        error->kind = NET_ERROR_OTHER;
        error->http_status = status;
        snprintf(error->message, sizeof(error->message), "%s", message);
    }
    return -1;
}

static void request_failure(request_t *request, const char *message) {
    // Preserve the useful callback error instead of replacing it with curl's
    // generic "write error" when a callback deliberately aborts a bad response.
    if (request->failure[0] == '\0') {
        snprintf(request->failure, sizeof(request->failure), "%s", message);
    }
}

// HTTP names use ASCII. Avoid platform-specific strcasecmp functions and never
// assume callback buffers have a terminating null byte.
static int text_equals(const char *text, size_t length, const char *expected) {
    if (length != strlen(expected)) {
        return 0;
    }
    for (size_t i = 0; i < length; i++) {
        char character = text[i];
        if (character >= 'A' && character <= 'Z') {
            character = (char) (character + ('a' - 'A'));
        }
        if (character != expected[i]) {
            return 0;
        }
    }
    return 1;
}

static int read_number(const char **position, const char *end, int64_t *number) {
    const char *cursor = *position;
    int64_t value = 0;
    if (cursor == end || *cursor < '0' || *cursor > '9') {
        return -1;
    }
    while (cursor != end && *cursor >= '0' && *cursor <= '9') {
        int digit = *cursor - '0';
        if (value > (INT64_MAX - digit) / 10) {
            return -1;
        }
        value = value * 10 + digit;
        cursor++;
    }
    *position = cursor;
    *number = value;
    return 0;
}

static int read_content_range(response_t *response, const char *value,
                              const char *end) {
    if (end - value < 6 || !text_equals(value, 5, "bytes") || value[5] != ' ') {
        return -1;
    }
    value += 6;
    if (value != end && *value == '*') {
        response->unsatisfied_range = 1;
        value++;
    } else {
        if (read_number(&value, end, &response->range_start) != 0 ||
            value == end || *value++ != '-' ||
            read_number(&value, end, &response->range_end) != 0 ||
            response->range_end < response->range_start) {
            return -1;
        }
    }
    if (value == end || *value++ != '/') {
        return -1;
    }
    if (value != end && *value == '*' && !response->unsatisfied_range) {
        value++;
    } else if (read_number(&value, end, &response->total) != 0) {
        return -1;
    }
    if (value != end || (!response->unsatisfied_range && response->total >= 0 &&
                        response->total <= response->range_end)) {
        return -1;
    }
    return 0;
}

// Repr-Digest is a structured dictionary of byte sequences. We support SHA-256
// and skip other algorithms, but never reinterpret Content-Digest on a range
// response as the digest of the complete file.
// Repr-Digest describes the complete representation, unlike Content-Digest on
// an individual range. Only the former can validate an assembled whole file.
static int read_repr_digest(response_t *response, const char *value, const char *end) {
    int entries = 0;
    while (value < end) {
        while (value < end && (*value == ' ' || *value == '\t')) value++;
        const char *key = value;
        if (value == end || !((*value >= 'a' && *value <= 'z') || *value == '*')) return -1;
        while (value < end && ((*value >= 'a' && *value <= 'z') || (*value >= '0' && *value <= '9') ||
               *value == '_' || *value == '-' || *value == '.' || *value == '*')) value++;
        int sha256 = value - key == 7 && memcmp(key, "sha-256", 7) == 0;
        if (end - value < 2 || *value++ != '=' || *value++ != ':') return -1;
        const char *encoded = value;
        while (value < end && *value != ':') {
            unsigned char c = (unsigned char)*value;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=')) return -1;
            value++;
        }
        if (value == end) return -1;
        if (sha256) {
            if (response->digest_seen || hash_sha256_base64(encoded, (size_t)(value - encoded), response->sha256) != 0) return -1;
            response->digest_seen = 1;
        }
        value++; entries++;
        while (value < end && (*value == ' ' || *value == '\t')) value++;
        if (value < end && *value != ',' && *value != ';') return -1;
        // Parameters do not change the digest. Respect quoted strings so a
        // comma inside a parameter is not mistaken for the next algorithm.
        int quoted = 0;
        while (value < end && (quoted || *value != ',')) {
            if (*value == '\"') quoted = !quoted;
            else if (*value == '\\' && quoted && value + 1 < end) value++;
            else if (!quoted && *value != ';' && *value != ' ' && *value != '\t' &&
                     (unsigned char)*value < 0x20) return -1;
            value++;
        }
        if (quoted) return -1;
        if (value < end && ++value == end) return -1;
    }
    return entries ? 0 : -1;
}

// This is the acceptance gate between metadata parsing and body writes.
// Guarded range failures must leave the caller's checkpoint output untouched.
static int finish_headers(request_t *request) {
    response_t *response = &request->response;
    response->headers_done = 1;

    // These are followed by another status/header block. Its status line will
    // reset response, so redirect sizes and ranges cannot leak into the result.
    if ((response->status >= 100 && response->status < 200 && response->status != 101) ||
        response->status == 301 || response->status == 302 ||
        response->status == 303 || response->status == 307 || response->status == 308) {
        if (request->frozen) {
            request->failure_kind = NET_ERROR_SOURCE_CHANGED;
            request_failure(request, "The resolved download link changed during the request.");
            return -1;
        }
        return 0;
    }

    if (request->kind == NET_PROBE && response->status == 416 &&
        response->has_range && response->unsatisfied_range && response->total == 0) {
        request->probe_stopped = 1;
        return -1;
    }
    if (response->status != 200 && response->status != 206) {
        if (request->frozen && response->status == 412) request->failure_kind = NET_ERROR_SOURCE_CHANGED;
        request_failure(request, "The server returned an unexpected HTTP status.");
        return -1;
    }
    if (response->encoded) {
        request_failure(request, "The server returned an unsupported content encoding.");
        return -1;
    }
    if (request->expected_etag != NULL &&
        ((response->has_etag && (response->etag == NULL || strcmp(response->etag, request->expected_etag) != 0)) ||
         (request->kind != NET_FULL && response->total != request->expected_total))) {
        request->failure_kind = NET_ERROR_SOURCE_CHANGED;
        request_failure(request, "The remote file version or total size changed.");
        return -1;
    }

    if (request->frozen && ((request->expected_sha256 != NULL && *request->expected_sha256 &&
        *response->sha256 && strcmp(request->expected_sha256, response->sha256)) ||
        (request->kind == NET_FULL && request->expected_total >= 0 && response->has_length &&
         response->length != request->expected_total))) {
        request->failure_kind = NET_ERROR_SOURCE_CHANGED;
        request_failure(request, "The file size or whole-file checksum changed during the request.");
        return -1;
    }

    if (request->kind == NET_PROBE && response->status == 200) {
        // The server ignored Range. We have its metadata; stop before receiving
        // the entire file. Only this specific intentional abort counts as success.
        request->probe_stopped = 1;
        return -1;
    }
    if (request->kind == NET_FULL) {
        if (response->status != 200) {
            request_failure(request, "A full download requires HTTP 200.");
            return -1;
        }
        request->expected = response->has_length ? response->length : -1;
    } else {
        // A Range option alone is insufficient: some servers send a whole file.
        // Validate the response before any bytes reach a chunk's output stream.
        if (response->status != 206 || !response->has_range ||
            response->unsatisfied_range || response->range_start != request->start ||
            response->range_end != request->end) {
            if (request->expected_etag != NULL) request->failure_kind = NET_ERROR_SOURCE_CHANGED;
            request_failure(request, "The server did not return the requested byte range.");
            return -1;
        }
        request->expected = request->end - request->start + 1;
        if (response->has_length && response->length != request->expected) {
            request_failure(request, "Content-Length does not match the requested range.");
            return -1;
        }
    }
    response->accepts_body = 1;
    return 0;
}

static size_t read_headers(char *data, size_t size, size_t count, void *argument) {
    request_t *request = argument;
    if (size != 0 && count > SIZE_MAX / size) {
        request_failure(request, "The response header is too large.");
        return 0;
    }
    size_t length = size * count;
    const char *end = data + length;
    while (end != data && (end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }

    if (end - data >= 5 && memcmp(data, "HTTP/", 5) == 0) {
        const char *status = memchr(data, ' ', (size_t) (end - data));
        if (status == NULL || end - status < 4 ||
            status[1] < '1' || status[1] > '5' ||
            status[2] < '0' || status[2] > '9' ||
            status[3] < '0' || status[3] > '9' ||
            (end - status > 4 && status[4] != ' ' && status[4] != '\t')) {
            request_failure(request, "The server returned an invalid HTTP status line.");
            return 0;
        }
        free(request->response.etag);
        memset(&request->response, 0, sizeof(response_t));
        request->response.length = -1;
        request->response.total = -1;
        request->response.status = (status[1] - '0') * 100 +
                                   (status[2] - '0') * 10 + status[3] - '0';
        return length;
    }

    response_t *response = &request->response;
    // Trailers cannot replace range/size/ETag metadata already used to accept
    // body bytes. A representation digest is different: it can legitimately
    // arrive at the end and will be verified before publication.
    if (response->headers_done) {
        const char *colon = memchr(data, ':', (size_t)(end - data));
        if (colon != NULL && text_equals(data, (size_t)(colon - data), "repr-digest")) {
            const char *value = colon + 1;
            while (value < end && (*value == ' ' || *value == '\t')) value++;
            if (read_repr_digest(response, value, end) != 0) {
                request->failure_kind = NET_ERROR_METADATA;
                request_failure(request, "The server returned a malformed or conflicting SHA-256 Repr-Digest trailer.");
                return 0;
            }
        }
        return length;
    }
    if (end == data) {
        return finish_headers(request) == 0 ? length : 0;
    }
    if (response->status != 200 && response->status != 206 && response->status != 416) {
        return length;
    }

    const char *colon = memchr(data, ':', (size_t) (end - data));
    if (colon == NULL) {
        request_failure(request, "The server returned a malformed HTTP header.");
        return 0;
    }
    const char *value = colon + 1;
    while (value != end && (*value == ' ' || *value == '\t')) {
        value++;
    }
    while (end != value && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    size_t name_length = (size_t) (colon - data);
    if (text_equals(data, name_length, "content-length")) {
        int64_t parsed;
        if (read_number(&value, end, &parsed) != 0 || value != end ||
            (response->has_length && response->length != parsed)) {
            request_failure(request, "The server returned an invalid Content-Length.");
            return 0;
        }
        response->has_length = 1;
        response->length = parsed;
    } else if (text_equals(data, name_length, "content-range")) {
        if (response->has_range || read_content_range(response, value, end) != 0) {
            request_failure(request, "The server returned an invalid Content-Range.");
            return 0;
        }
        response->has_range = 1;
    } else if (text_equals(data, name_length, "content-encoding")) {
        if (!text_equals(value, (size_t) (end - value), "identity")) {
            response->encoded = 1;
        }
    } else if (text_equals(data, name_length, "repr-digest")) {
        if (read_repr_digest(response, value, end) != 0) {
            request->failure_kind = NET_ERROR_METADATA;
            request_failure(request, "The server returned a malformed or conflicting SHA-256 Repr-Digest.");
            return 0;
        }
    } else if (text_equals(data, name_length, "etag")) {
        if (response->has_etag) {
            request_failure(request, "The server returned duplicate ETags.");
            return 0;
        }
        response->has_etag = 1;
        // A weak validator is useful for caches but cannot protect byte ranges.
        if (end - value >= 2 && value[0] == '"' && end[-1] == '"') {
            for (const char *cursor = value + 1; cursor < end - 1; cursor++) {
                if ((unsigned char) *cursor < 0x21 || *cursor == '"' || *cursor == 0x7f) {
                    request_failure(request, "The server returned an invalid ETag.");
                    return 0;
                }
            }
            size_t tag_length = (size_t) (end - value);
            response->etag = malloc(tag_length + 1);
            if (response->etag == NULL) {
                request_failure(request, "Unable to allocate the remote ETag.");
                return 0;
            }
            memcpy(response->etag, value, tag_length);
            response->etag[tag_length] = '\0';
        }
    }
    return length;
}

static size_t write_body(char *data, size_t size, size_t count, void *argument) {
    request_t *request = argument;
    if (size != 0 && count > SIZE_MAX / size) {
        request_failure(request, "The response body is too large.");
        return 0;
    }
    size_t length = size * count;
    if (!request->response.accepts_body) {
        request_failure(request, "Received data before a valid response header.");
        return 0;
    }
    if ((uintmax_t) length > (uintmax_t) (INT64_MAX - request->received) ||
        (request->expected >= 0 &&
         (uintmax_t) length > (uintmax_t) (request->expected - request->received))) {
        request_failure(request, "The server sent more bytes than expected.");
        return 0;
    }
    if (request->kind != NET_PROBE &&
        fwrite(data, 1, length, request->output) != length) {
        request_failure(request, "Unable to write the downloaded data.");
        return 0;
    }
    request->received += (int64_t) length;
    if (request->progress != NULL && request->kind != NET_PROBE)
        request->progress(request->progress_argument, (int64_t) length);
    return length;
}

int net_init(net_error_t *error) {
    clear_error(error);
    if (net_initialized) {
        return 0;
    }
    CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (result != CURLE_OK) {
        return report_error(error, 0, curl_easy_strerror(result));
    }
    net_initialized = 1;
    return 0;
}

void net_cleanup(void) {
    if (net_initialized) {
        curl_global_cleanup();
        net_initialized = 0;
    }
}

static int request_canceled(void *argument, curl_off_t total, curl_off_t received,
                            curl_off_t upload_total, curl_off_t uploaded) {
    (void)total; (void)received; (void)upload_total; (void)uploaded;
    request_t *request = argument;
    return request->cancel && request->cancel(request->progress_argument);
}

static int perform_request(const char *url, request_t *request, net_error_t *error) {
    clear_error(error);
    if (!net_initialized) {
        return report_error(error, 0, "Call net_init before making requests.");
    }
    if (url == NULL ||
        !((strlen(url) >= 7 && text_equals(url, 7, "http://")) ||
          (strlen(url) >= 8 && text_equals(url, 8, "https://")))) {
        return report_error(error, 0, "A valid HTTP or HTTPS URL is required.");
    }
    if (request->kind != NET_PROBE && request->output == NULL) {
        return report_error(error, 0, "An output stream is required.");
    }

    // Handles and callback state belong to this request, never to a shared worker.
    CURL *handle = curl_easy_init();
    if (handle == NULL) {
        return report_error(error, 0, "Unable to create a network request.");
    }
    CURLcode result;
    struct curl_slist *headers = NULL;
    char range[64];
    request->expected = -1;

    // Keep all option failures on the same cleanup path, including failures that
    // occur before curl_easy_perform has started a connection.
#define SET_OPTION(option, value) do { \
    result = curl_easy_setopt(handle, option, value); \
    if (result != CURLE_OK) { \
        goto complete; \
    } \
} while (0)

    SET_OPTION(CURLOPT_ERRORBUFFER, request->curl_error);
    SET_OPTION(CURLOPT_URL, url);
    SET_OPTION(CURLOPT_PROTOCOLS_STR, "http,https");
    SET_OPTION(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    SET_OPTION(CURLOPT_FOLLOWLOCATION, request->frozen ? 0L : 1L);
    SET_OPTION(CURLOPT_MAXREDIRS, 5L);
    SET_OPTION(CURLOPT_NOSIGNAL, 1L);
    SET_OPTION(CURLOPT_CONNECTTIMEOUT, 30L);
    if (request->timeout_ms > 0) SET_OPTION(CURLOPT_TIMEOUT_MS, request->timeout_ms);
    SET_OPTION(CURLOPT_LOW_SPEED_LIMIT, 1L);
    SET_OPTION(CURLOPT_LOW_SPEED_TIME, 60L);
    SET_OPTION(CURLOPT_SSL_VERIFYPEER, 1L);
    SET_OPTION(CURLOPT_SSL_VERIFYHOST, 2L);
    // Byte offsets and server digests refer to the stored representation. Avoid
    // transparent decoding, which would make received offsets describe different bytes.
    SET_OPTION(CURLOPT_ACCEPT_ENCODING, "identity");
    SET_OPTION(CURLOPT_HTTP_CONTENT_DECODING, 0L);
    // Proxy CONNECT headers describe the tunnel, not the downloaded resource.
    SET_OPTION(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    SET_OPTION(CURLOPT_HEADERFUNCTION, read_headers);
    SET_OPTION(CURLOPT_HEADERDATA, request);
    SET_OPTION(CURLOPT_WRITEFUNCTION, write_body);
    SET_OPTION(CURLOPT_WRITEDATA, request);
    if (request->cancel) {
        SET_OPTION(CURLOPT_NOPROGRESS, 0L);
        SET_OPTION(CURLOPT_XFERINFOFUNCTION, request_canceled);
        SET_OPTION(CURLOPT_XFERINFODATA, request);
    }
    if (request->kind == NET_PROBE) {
        headers = curl_slist_append(NULL, "Want-Repr-Digest: sha-256=10");
        if (headers == NULL) { result = CURLE_OUT_OF_MEMORY; goto complete; }
        SET_OPTION(CURLOPT_HTTPHEADER, headers);
    }
    if (request->expected_etag != NULL) {
        size_t length = strlen(request->expected_etag);
        char *header = length <= SIZE_MAX - 11 ? malloc(length + 11) : NULL;
        if (header == NULL) {
            result = CURLE_OUT_OF_MEMORY;
            goto complete;
        }
        snprintf(header, length + 11, request->kind == NET_FULL ? "If-Match: %s" : "If-Range: %s", request->expected_etag);
        headers = curl_slist_append(NULL, header);
        free(header);
        if (headers == NULL) {
            result = CURLE_OUT_OF_MEMORY;
            goto complete;
        }
        SET_OPTION(CURLOPT_HTTPHEADER, headers);
        SET_OPTION(CURLOPT_HEADEROPT, (long) CURLHEADER_SEPARATE);
        SET_OPTION(CURLOPT_FOLLOWLOCATION, 0L);
    }
    if (request->kind != NET_FULL) {
        snprintf(range, sizeof(range), "%" PRId64 "-%" PRId64,
                 request->start, request->end);
        SET_OPTION(CURLOPT_RANGE, range);
    }
    result = curl_easy_perform(handle);
    if (request->capture_url && (result == CURLE_OK ||
        (request->probe_stopped && result == CURLE_WRITE_ERROR))) {
        char *resolved = NULL;
        CURLcode queried = curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &resolved);
        if (queried != CURLE_OK || resolved == NULL) {
            result = queried != CURLE_OK ? queried : CURLE_URL_MALFORMAT;
        } else {
            request->effective_url = malloc(strlen(resolved) + 1);
            if (request->effective_url == NULL) result = CURLE_OUT_OF_MEMORY;
            else strcpy(request->effective_url, resolved);
        }
    }

complete:
#undef SET_OPTION
    curl_easy_cleanup(handle);
    curl_slist_free_all(headers);
    if (result == CURLE_ABORTED_BY_CALLBACK && request->cancel) {
        int rc = report_error(error, request->response.status, "Download canceled by the user.");
        if (error) error->kind = NET_ERROR_CANCELED;
        return rc;
    }
    // A deliberate metadata-only abort uses curl's write-error path. Do not
    // mistake any other callback failure for a successful probe.
    if (request->probe_stopped && result == CURLE_WRITE_ERROR &&
        request->failure[0] == '\0') {
        if (error != NULL) {
            error->http_status = request->response.status;
        }
        return 0;
    }
    if (result != CURLE_OK) {
        const char *message = request->failure;
        if (*message == '\0') {
            message = request->curl_error[0] != '\0' ? request->curl_error :
                      curl_easy_strerror(result);
        }
        int reported = report_error(error, request->response.status, message);
        if (error != NULL) error->kind = request->failure_kind;
        return reported;
    }
    if (!request->response.accepts_body) {
        return report_error(error, request->response.status,
                            "The server did not return a usable download response.");
    }
    if (request->expected >= 0 && request->received != request->expected) {
        return report_error(error, request->response.status,
                            "The server sent fewer bytes than expected.");
    }
    if (error != NULL) {
        error->http_status = request->response.status;
    }
    return 0;
}

int net_get_file_info(const char *url, net_file_info_t *info, net_error_t *error) {
    return net_get_file_info_timeout(url, info, 0, error);
}

int net_get_file_info_timeout(const char *url, net_file_info_t *info, long timeout_ms, net_error_t *error) {
    if (info == NULL) {
        return report_error(error, 0, "A metadata output pointer is required.");
    }
    request_t request = {0};
    request.kind = NET_PROBE;
    request.timeout_ms = timeout_ms;
    if (perform_request(url, &request, error) != 0) {
        free(request.response.etag);
        return -1;
    }
    info->supports_ranges = request.response.status == 206;
    if (info->supports_ranges || request.response.status == 416) {
        info->size = request.response.total;
    } else {
        info->size = request.response.has_length ? request.response.length : -1;
    }
    free(request.response.etag);
    return 0;
}

int net_download_file(const char *url, FILE *output, net_error_t *error) {
    return net_download_file_progress(url, output, NULL, NULL, error);
}

int net_download_file_progress(const char *url, FILE *output,
                              net_progress_fn progress, void *argument, net_error_t *error) {
    request_t request = {0};
    request.kind = NET_FULL;
    request.output = output;
    request.progress = progress;
    request.progress_argument = argument;
    int result = perform_request(url, &request, error);
    free(request.response.etag);
    return result;
}

int net_download_range(const char *url, int64_t start, int64_t end,
                       FILE *output, net_error_t *error) {
    if (start < 0 || end < start || end - start == INT64_MAX) {
        return report_error(error, 0, "The byte range is invalid or too large.");
    }
    request_t request = {0};
    request.kind = NET_RANGE;
    request.output = output;
    request.start = start;
    request.end = end;
    int result = perform_request(url, &request, error);
    free(request.response.etag);
    return result;
}

void net_resource_info_clear(net_resource_info_t *info) {
    if (info == NULL) return;
    free(info->effective_url);
    free(info->etag);
    memset(info, 0, sizeof(*info));
}

int net_get_resource_info(const char *url, net_resource_info_t *info, net_error_t *error) {
    return net_get_resource_info_cancelable(url, info, NULL, NULL, error);
}

int net_get_resource_info_cancelable(const char *url, net_resource_info_t *info,
    net_cancel_fn cancel, void *argument, net_error_t *error) {
    if (info == NULL) return report_error(error, 0, "A resource metadata output is required.");
    request_t request = {0};
    request.kind = NET_PROBE;
    request.capture_url = 1;
    request.cancel = cancel; request.progress_argument = argument;
    int result = perform_request(url, &request, error);
    if (result == 0 && request.response.etag == NULL) {
        request.response.etag = calloc(1, 1);
        if (request.response.etag == NULL) result = report_error(error, request.response.status, "Unable to allocate metadata.");
    }
    if (result == 0) {
        info->effective_url = request.effective_url;
        info->etag = request.response.etag;
        memcpy(info->sha256, request.response.sha256, sizeof(info->sha256));
        info->file.supports_ranges = request.response.status == 206;
        info->file.size = request.response.status == 206 || request.response.status == 416 ?
                          request.response.total : request.response.has_length ? request.response.length : -1;
    } else {
        free(request.effective_url);
        free(request.response.etag);
    }
    return result;
}

int net_download_range_guarded(const char *effective_url, const char *etag,
                               int64_t total_size, int64_t start, int64_t end,
                               FILE *output, net_error_t *error) {
    return net_download_range_guarded_progress(effective_url, etag, total_size, start, end,
                                               output, NULL, NULL, error);
}

int net_download_range_guarded_progress(const char *effective_url, const char *etag,
    int64_t total_size, int64_t start, int64_t end, FILE *output,
    net_progress_fn progress, void *argument, net_error_t *error) {
    return net_download_range_guarded_cancelable(effective_url, etag, total_size, start, end,
        output, progress, NULL, argument, error);
}

int net_download_range_guarded_cancelable(const char *effective_url, const char *etag,
    int64_t total_size, int64_t start, int64_t end, FILE *output,
    net_progress_fn progress, net_cancel_fn cancel, void *argument, net_error_t *error) {
    size_t length = etag != NULL ? strlen(etag) : 0;
    if (length < 2 || etag[0] != '"' || etag[length - 1] != '"' ||
        total_size <= 0 || start < 0 || end < start || end >= total_size) {
        return report_error(error, 0, "A valid guarded range and strong ETag are required.");
    }
    for (size_t i = 1; i + 1 < length; i++) {
        if ((unsigned char) etag[i] < 0x21 || etag[i] == '"' || etag[i] == 0x7f) {
            return report_error(error, 0, "The ETag is invalid.");
        }
    }
    request_t request = {0};
    request.kind = NET_RANGE;
    request.output = output;
    request.start = start;
    request.end = end;
    request.frozen = 1;
    request.expected_etag = etag;
    request.expected_total = total_size;
    request.progress = progress;
    request.progress_argument = argument;
    request.cancel = cancel;
    int result = perform_request(effective_url, &request, error);
    free(request.response.etag);
    return result;
}

int net_download_file_checked(const char *effective_url, const char *etag, int64_t size,
    const char *sha256, FILE *output, net_progress_fn progress, void *argument,
    char server_sha256[65], net_error_t *error) {
    return net_download_file_checked_cancelable(effective_url, etag, size, sha256,
        output, progress, NULL, argument, server_sha256, error);
}

int net_download_file_checked_cancelable(const char *effective_url, const char *etag, int64_t size,
    const char *sha256, FILE *output, net_progress_fn progress, net_cancel_fn cancel, void *argument,
    char server_sha256[65], net_error_t *error) {
    size_t length = etag != NULL ? strlen(etag) : 0;
    if (size < -1 || (sha256 != NULL && *sha256 && !hash_sha256_valid(sha256)))
        return report_error(error, 0, "Invalid full-file size or SHA-256.");
    if (length) {
        if (length < 2 || etag[0] != '"' || etag[length - 1] != '"')
            return report_error(error, 0, "A strong ETag is required for If-Match.");
        for (size_t i = 1; i + 1 < length; i++)
            if ((unsigned char)etag[i] < 0x21 || etag[i] == '"' || etag[i] == 0x7f)
                return report_error(error, 0, "The ETag is invalid.");
    }
    request_t request = {0};
    request.kind = NET_FULL; request.frozen = 1;
    request.output = output; request.expected_total = size;
    request.expected_etag = etag != NULL && *etag ? etag : NULL;
    request.expected_sha256 = sha256;
    request.progress = progress; request.progress_argument = argument;
    request.cancel = cancel;
    int result = perform_request(effective_url, &request, error);
    if (result == 0 && server_sha256 != NULL) memcpy(server_sha256, request.response.sha256, 65);
    free(request.response.etag);
    return result;
}
