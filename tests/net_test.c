#include "net.h"
#include "thread.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); \
        abort(); \
    } \
} while (0)

static void make_url(char *url, size_t capacity, const char *base, const char *path) {
    int length = snprintf(url, capacity, "%s%s", base, path);
    CHECK(length >= 0 && (size_t) length < capacity);
}

static FILE* temporary_file(void) {
    FILE *output = tmpfile();
    CHECK(output != NULL);
    return output;
}

static void check_bytes(FILE *output, int start, int length) {
    CHECK(fflush(output) == 0);
    CHECK(fseek(output, 0, SEEK_SET) == 0);
    for (int i = 0; i < length; i++) {
        CHECK(fgetc(output) == (start + i) % 256);
    }
    CHECK(fgetc(output) == EOF);
    CHECK(!ferror(output));
}

static void test_metadata(const char *base) {
    const char *paths[] = {"/file", "/redirect", "/interim", "/no-length", "/trailers"};
    net_error_t error;
    net_file_info_t info;
    char url[256];
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        make_url(url, sizeof(url), base, paths[i]);
        CHECK(net_get_file_info(url, &info, &error) == 0);
        CHECK(info.size == 8192 && info.supports_ranges == 1);
        CHECK(error.http_status == 206 && error.message[0] == '\0');
    }
    make_url(url, sizeof(url), base, "/ignore");
    CHECK(net_get_file_info(url, &info, &error) == 0);
    CHECK(info.size == 8192 && info.supports_ranges == 0);
    CHECK(error.http_status == 200 && error.message[0] == '\0');

    make_url(url, sizeof(url), base, "/unknown");
    CHECK(net_get_file_info(url, &info, NULL) == 0);
    CHECK(info.size == -1 && info.supports_ranges == 0);
    make_url(url, sizeof(url), base, "/unknown-total");
    CHECK(net_get_file_info(url, &info, NULL) == 0);
    CHECK(info.size == -1 && info.supports_ranges == 1);
    make_url(url, sizeof(url), base, "/empty");
    CHECK(net_get_file_info(url, &info, &error) == 0);
    CHECK(info.size == 0 && info.supports_ranges == 0);
    CHECK(error.http_status == 416);

    make_url(url, sizeof(url), base, "/truncated");
    info.size = 123;
    info.supports_ranges = 7;
    CHECK(net_get_file_info(url, &info, &error) == -1);
    CHECK(info.size == 123 && info.supports_ranges == 7);
}

static void test_full_downloads(const char *base) {
    const char *paths[] = {"/file", "/ignore", "/unknown", "/redirect", "/interim"};
    char url[256];
    net_error_t error;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *output = temporary_file();
        make_url(url, sizeof(url), base, paths[i]);
        CHECK(net_download_file(url, output, &error) == 0);
        CHECK(error.http_status == 200 && error.message[0] == '\0');
        check_bytes(output, 0, 8192);
        CHECK(fclose(output) == 0);
    }
    FILE *output = temporary_file();
    make_url(url, sizeof(url), base, "/empty");
    CHECK(net_download_file(url, output, NULL) == 0);
    check_bytes(output, 0, 0);
    CHECK(fclose(output) == 0);

    // A successful request appends at the current position and leaves FILE* open.
    output = temporary_file();
    CHECK(fwrite("prefix", 1, 6, output) == 6);
    make_url(url, sizeof(url), base, "/file");
    CHECK(net_download_file(url, output, NULL) == 0);
    CHECK(ftell(output) == 8198);
    CHECK(fseek(output, 0, SEEK_SET) == 0);
    char prefix[6];
    CHECK(fread(prefix, 1, sizeof(prefix), output) == sizeof(prefix));
    CHECK(memcmp(prefix, "prefix", sizeof(prefix)) == 0);
    CHECK(fclose(output) == 0);
}

static void test_ranges(const char *base) {
    // Reusing an error output must not carry a previous source-change category
    // into an unrelated invalid argument failure.
    FILE *invalid = temporary_file();
    net_error_t previous = {.kind = NET_ERROR_SOURCE_CHANGED};
    CHECK(net_download_range("http://127.0.0.1/unused", -1, 10, invalid, &previous) == -1);
    CHECK(previous.kind == NET_ERROR_OTHER);
    CHECK(fclose(invalid) == 0);
    const char *paths[] = {"/file", "/redirect", "/interim", "/no-length",
                           "/unknown-total", "/trailers"};
    char url[256];
    net_error_t error;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *output = temporary_file();
        make_url(url, sizeof(url), base, paths[i]);
        CHECK(net_download_range(url, 100, 999, output, &error) == 0);
        CHECK(error.http_status == 206 && error.message[0] == '\0');
        check_bytes(output, 100, 900);
        CHECK(fclose(output) == 0);
    }
    FILE *output = temporary_file();
    make_url(url, sizeof(url), base, "/file");
    CHECK(net_download_range(url, 8191, 8191, output, NULL) == 0);
    check_bytes(output, 8191, 1);
    CHECK(fclose(output) == 0);
}

static void test_bad_responses(const char *base) {
    const char *paths[] = {"/ignore", "/missing-range", "/wrong-range",
                           "/invalid-total", "/malformed-range", "/overflow-range",
                           "/wrong-length", "/duplicate-range", "/encoded",
                           "/error", "/redirect-loop", "/redirect-file"};
    char url[256];
    net_error_t error;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *output = temporary_file();
        make_url(url, sizeof(url), base, paths[i]);
        CHECK(net_download_range(url, 100, 199, output, &error) == -1);
        CHECK(error.message[0] != '\0');
        // A wrong status/range must be rejected before touching the chunk file.
        CHECK(ftell(output) == 0);
        CHECK(fclose(output) == 0);
    }
    const char *body_errors[] = {"/truncated", "/oversized"};
    for (size_t i = 0; i < sizeof(body_errors) / sizeof(body_errors[0]); i++) {
        FILE *output = temporary_file();
        make_url(url, sizeof(url), base, body_errors[i]);
        CHECK(net_download_range(url, 100, 199, output, &error) == -1);
        CHECK(error.http_status == 206 && error.message[0] != '\0');
        CHECK(ftell(output) <= 100);
        CHECK(fclose(output) == 0);
    }
    FILE *output = temporary_file();
    make_url(url, sizeof(url), base, "/file");
    CHECK(net_download_range(url, 9000, 9999, output, &error) == -1);
    CHECK(error.http_status == 416);
    CHECK(ftell(output) == 0);
    make_url(url, sizeof(url), base, "/unsolicited-range");
    CHECK(net_download_file(url, output, &error) == -1);
    CHECK(error.http_status == 206);
    make_url(url, sizeof(url), base, "/error");
    CHECK(net_download_file(url, output, &error) == -1);
    CHECK(error.http_status == 404 && ftell(output) == 0);
    CHECK(fclose(output) == 0);
}

static void test_invalid_arguments(const char *base) {
    net_error_t error;
    net_file_info_t info;
    FILE *output = temporary_file();
    CHECK(net_get_file_info(NULL, &info, &error) == -1);
    CHECK(error.http_status == 0 && error.message[0] != '\0');
    CHECK(net_get_file_info(base, NULL, &error) == -1);
    CHECK(net_get_file_info("file:///tmp/example", &info, &error) == -1);
    CHECK(net_get_file_info("ftp://example.com/file", &info, &error) == -1);
    CHECK(net_get_file_info("", &info, NULL) == -1);
    CHECK(net_download_file(base, NULL, &error) == -1);
    CHECK(net_download_range(base, -1, 10, output, &error) == -1);
    CHECK(net_download_range(base, 10, 0, output, &error) == -1);
    CHECK(net_download_range(base, 0, INT64_MAX, output, &error) == -1);
    CHECK(ftell(output) == 0);
    CHECK(fclose(output) == 0);
}

typedef struct {
    const char *url;
    int64_t start;
    int64_t end;
    FILE *output;
    int result;
    net_error_t error;
} chunk_t;

static void download_chunk(void *argument) {
    chunk_t *chunk = argument;
    chunk->result = net_download_range(chunk->url, chunk->start, chunk->end,
                                      chunk->output, &chunk->error);
}

static void test_parallel_chunks(const char *base) {
    char url[256];
    make_url(url, sizeof(url), base, "/file");
    thread_pool_t *pool = thread_pool_create(4);
    CHECK(pool != NULL);
    chunk_t chunks[8] = {0};
    for (int i = 0; i < 8; i++) {
        chunks[i].url = url;
        chunks[i].start = i * 1024;
        chunks[i].end = (i + 1) * 1024 - 1;
        chunks[i].output = temporary_file();
        chunks[i].result = -1;
        CHECK(thread_pool_submit(pool, download_chunk, &chunks[i]) == 0);
    }
    thread_pool_destroy(pool);

    FILE *assembled = temporary_file();
    for (int i = 0; i < 8; i++) {
        CHECK(chunks[i].result == 0 && chunks[i].error.http_status == 206);
        check_bytes(chunks[i].output, i * 1024, 1024);
        CHECK(fseek(chunks[i].output, 0, SEEK_SET) == 0);
        unsigned char data[1024];
        CHECK(fread(data, 1, sizeof(data), chunks[i].output) == sizeof(data));
        CHECK(fwrite(data, 1, sizeof(data), assembled) == sizeof(data));
        CHECK(fclose(chunks[i].output) == 0);
    }
    check_bytes(assembled, 0, 8192);
    CHECK(fclose(assembled) == 0);
}

static int cancel_request(void *argument) {
    int *calls = argument;
    (*calls)++;
    return 1;
}

static void test_cancellation(const char *base) {
    char url[256]; make_url(url, sizeof(url), base, "/file");
    net_error_t error = {0}; net_resource_info_t info = {0};
    int calls = 0;
    CHECK(net_get_resource_info_cancelable(url, &info, cancel_request, &calls, &error) == -1);
    CHECK(error.kind == NET_ERROR_CANCELED && calls > 0 && !info.effective_url);
    FILE *output = temporary_file();
    CHECK(net_download_range_guarded_cancelable(url, "\"v1\"", 8192, 0, 99,
        output, NULL, cancel_request, &calls, &error) == -1);
    CHECK(error.kind == NET_ERROR_CANCELED && ftell(output) == 0);
    CHECK(net_download_file_checked_cancelable(url, NULL, -1, NULL, output,
        NULL, cancel_request, &calls, NULL, &error) == -1);
    CHECK(error.kind == NET_ERROR_CANCELED && ftell(output) == 0);
    CHECK(fclose(output) == 0);
    CHECK(net_get_resource_info(url, &info, &error) == 0 && error.kind == NET_ERROR_OTHER);
    net_resource_info_clear(&info);
}

int main(int argc, char **argv) {
    CHECK(argc == 3);
    net_error_t error;
    net_file_info_t info;
    CHECK(net_get_file_info(argv[1], &info, &error) == -1);
    CHECK(net_init(&error) == 0);
    CHECK(net_init(&error) == 0);
    test_invalid_arguments(argv[1]);
    test_cancellation(argv[1]);
    test_metadata(argv[1]);
    test_full_downloads(argv[1]);
    test_ranges(argv[1]);
    test_bad_responses(argv[1]);
    test_parallel_chunks(argv[1]);

    FILE *output = temporary_file();
    CHECK(net_download_file(argv[2], output, &error) == -1);
    CHECK(error.http_status == 0 && error.message[0] != '\0');
    CHECK(fclose(output) == 0);
    // The executable can be read, but an rb stream must reject body writes.
    output = fopen(argv[0], "rb");
    CHECK(output != NULL);
    char url[256];
    make_url(url, sizeof(url), argv[1], "/file");
    CHECK(net_download_file(url, output, &error) == -1);
    CHECK(strstr(error.message, "write") != NULL && ferror(output));
    CHECK(fclose(output) == 0);

    net_cleanup();
    net_cleanup();
    CHECK(net_get_file_info(argv[1], &info, &error) == -1);
    CHECK(net_init(NULL) == 0);
    net_cleanup();
    puts("Network helper tests passed.");
    return 0;
}
