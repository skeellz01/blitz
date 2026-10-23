//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef BLITZ_NET_H
#define BLITZ_NET_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    int64_t size;          // -1 when the server does not report a size.
    int supports_ranges;  // Confirmed by requesting the first byte.
} net_file_info_t;

// Owned metadata for resumable downloads. Initialize to {0}, clear before reuse.
// The original lightweight metadata function remains available below.
typedef struct {
    net_file_info_t file;
    char *effective_url;
    char *etag; // Empty when no strong ETag was supplied.
    char sha256[65]; // Whole-representation Repr-Digest only; empty if unavailable.
} net_resource_info_t;

typedef enum { NET_ERROR_OTHER, NET_ERROR_SOURCE_CHANGED, NET_ERROR_METADATA, NET_ERROR_CANCELED } net_error_kind_t;
typedef struct {
    net_error_kind_t kind;
    long http_status;     // 0 if no HTTP response was received.
    char message[256];
} net_error_t;

// Call on the controlling thread before creating workers, then clean up after
// joining them. Both functions are idempotent; neither may run during a request.
int net_init(net_error_t *error);
void net_cleanup(void);

// Returns 0 on success or -1 on failure. error may be NULL for every operation.
// Metadata is written to info only on success. Unknown sizes remain -1.
int net_get_file_info_timeout(const char *url, net_file_info_t *info, long timeout_ms, net_error_t *error);
int net_get_file_info(const char *url, net_file_info_t *info, net_error_t *error);
int net_get_resource_info(const char *url, net_resource_info_t *info, net_error_t *error);
void net_resource_info_clear(net_resource_info_t *info);

// Open output in binary mode ("wb"). These functions write at its current
// position without seeking, flushing, or closing it. Check fclose/fflush errors
// yourself, and discard partial output if a request fails.
int net_download_file(const char *url, FILE *output, net_error_t *error);

// start and end are inclusive, so requesting 0 through 99 downloads 100 bytes.
// Each concurrent request needs its own output stream and error structure.
// Use separate chunk files; do not share a FILE* between workers.
int net_download_range(const char *url, int64_t start, int64_t end,
                      FILE *output, net_error_t *error);

// Request the already-resolved URL without further redirects. If-Range protects
// against version changes; a 200 response, wrong total, or conflicting ETag fails
// before any bytes are written. etag must be a strong, quoted HTTP entity tag.
int net_download_range_guarded(const char *effective_url, const char *etag,
                               int64_t total_size, int64_t start, int64_t end,
                               FILE *output, net_error_t *error);

// Observers run on the request's worker after successful body writes. bytes is
// the accepted delta, never probe/redirect data. Observers must not block or call
// scheduler APIs; argument must remain alive until the request returns.
typedef void (*net_progress_fn)(void *argument, int64_t bytes);
// Cancellation is polled during connection/probing and idle transfers as well
// as body writes. Return nonzero to abort; never call scheduler APIs here.
typedef int (*net_cancel_fn)(void *argument);
int net_get_resource_info_cancelable(const char *url, net_resource_info_t *info,
    net_cancel_fn cancel, void *argument, net_error_t *error);
int net_download_range_guarded_cancelable(const char *effective_url, const char *etag,
    int64_t total_size, int64_t start, int64_t end, FILE *output,
    net_progress_fn progress, net_cancel_fn cancel, void *argument, net_error_t *error);
int net_download_file_checked_cancelable(const char *effective_url, const char *etag, int64_t size,
    const char *sha256, FILE *output, net_progress_fn progress, net_cancel_fn cancel, void *argument,
    char server_sha256[65], net_error_t *error);
int net_download_file_progress(const char *url, FILE *output,
                              net_progress_fn progress, void *argument, net_error_t *error);
int net_download_range_guarded_progress(const char *effective_url, const char *etag,
    int64_t total_size, int64_t start, int64_t end, FILE *output,
    net_progress_fn progress, void *argument, net_error_t *error);

// A full request pinned to the probed resource. If-Match is used when a strong
// ETag is available; the caller also verifies the final whole-file checksum.
int net_download_file_checked(const char *effective_url, const char *etag, int64_t size,
    const char *sha256, FILE *output, net_progress_fn progress, void *argument,
    char server_sha256[65], net_error_t *error);

// Requests are blocking and safe to run on separate pool workers. They support
// HTTP/HTTPS, follow up to five redirects, and verify HTTPS certificates. The
// caller must keep the URL and output alive until the request returns.
//
// Example (also handle application-specific cleanup of any partial file):
// net_error_t error;
// if (net_init(&error) == 0) {
//     FILE *output = fopen("download.bin", "wb");
//     if (output != NULL) {
//         if (net_download_file(url, output, &error) != 0) {
//             fprintf(stderr, "%s\n", error.message);
//         }
//         if (fclose(output) != 0) {
//             fprintf(stderr, "Unable to finish writing the download.\n");
//         }
//     }
//     net_cleanup();
// }

#endif //BLITZ_NET_H
