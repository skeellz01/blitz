// Server representation digests identify remote content; local sidecars protect
// saved checkpoint bytes. A locally computed hash alone cannot identify a remote file.
#include "hash.h"

#include <openssl/evp.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static int fail(file_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

static void hex_digest(const unsigned char *bytes, char output[65]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        output[i * 2] = digits[bytes[i] >> 4];
        output[i * 2 + 1] = digits[bytes[i] & 15];
    }
    output[64] = '\0';
}

int hash_sha256_valid(const char *text) {
    if (text == NULL || strlen(text) != 64) return 0;
    for (size_t i = 0; i < 64; i++)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return 0;
    return 1;
}

int hash_sha256_base64(const char *text, size_t length, char output[65]) {
    // A SHA-256 digest encodes to exactly 44 bytes, including one '='. Round
    // trip the encoding so permissive decoder behavior cannot accept junk.
    if (length != 44 || text[43] != '=') return -1;
    unsigned char bytes[33], canonical[45];
    if (EVP_DecodeBlock(bytes, (const unsigned char *) text, 44) != 33 ||
        EVP_EncodeBlock(canonical, bytes, 32) != 44 || memcmp(canonical, text, 44) != 0) return -1;
    hex_digest(bytes, output);
    return 0;
}

static int hash_stream(FILE *input, FILE *copy, char output[65], file_error_t *error) {
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (context == NULL) return fail(error, "Unable to allocate a SHA-256 context.");
    int result = EVP_DigestInit_ex(context, EVP_sha256(), NULL) == 1 ? 0 : -1;
    unsigned char buffer[65536], digest[EVP_MAX_MD_SIZE];
    size_t count;
    while (result == 0 && (count = fread(buffer, 1, sizeof(buffer), input)) != 0)
        if (EVP_DigestUpdate(context, buffer, count) != 1 ||
            (copy != NULL && fwrite(buffer, 1, count, copy) != count)) result = -1;
    unsigned length = 0;
    if (ferror(input) || result != 0 || EVP_DigestFinal_ex(context, digest, &length) != 1 || length != 32)
        result = fail(error, "Unable to read or hash downloaded data.");
    else hex_digest(digest, output);
    EVP_MD_CTX_free(context);
    return result;
}

int hash_sha256_stream(FILE *input, char output[65], file_error_t *error) {
    return hash_stream(input, NULL, output, error);
}

int hash_sha256_file(const char *path, char output[65], file_error_t *error) {
    FILE *input = file_open(path, "rb", error);
    if (input == NULL) return -1;
    int result = hash_sha256_stream(input, output, error);
    if (fclose(input) != 0 && result == 0) result = fail(error, "Unable to close a hashed file.");
    return result;
}

static char* sidecar_path(const char *path) {
    size_t length = strlen(path);
    char *result = length <= SIZE_MAX - 8 ? malloc(length + 8) : NULL;
    if (result != NULL) snprintf(result, length + 8, "%s.sha256", path);
    return result;
}

// Bind a sidecar to its inclusive byte range as well as the content digest;
// equal-sized pieces at different offsets must not be interchangeable.
int hash_checkpoint_save(const char *path, int64_t start, int64_t end,
                         char output[65], file_error_t *error) {
    if (hash_sha256_file(path, output, error) != 0) return -1;
    char *sidecar = sidecar_path(path);
    if (sidecar == NULL) return fail(error, "Unable to allocate a checkpoint checksum path.");
    char contents[160];
    int length = snprintf(contents, sizeof(contents), "1 %" PRId64 " %" PRId64 " %s\n", start, end, output);
    int result = file_write_atomic(sidecar, contents, (size_t) length, error);
    free(sidecar);
    return result;
}

int hash_checkpoint_check(const char *path, int64_t start, int64_t end,
                          char output[65], file_error_t *error) {
    char *sidecar = sidecar_path(path);
    if (sidecar == NULL) return fail(error, "Unable to allocate a checkpoint checksum path.");
    int exists = file_exists(sidecar, error);
    unsigned char *contents = NULL;
    size_t length = 0;
    int result = exists < 0 ? -1 : 0;
    int64_t sidecar_size = 0;
    if (exists == 1 && file_size(sidecar, &sidecar_size, error) != 0) result = -1;
    if (result < 0 || (exists == 1 && (sidecar_size <= 0 || sidecar_size >= 160))) { free(sidecar); return result; }
    if (exists == 1 && file_read_all(sidecar, &contents, &length, error) != 0) result = -1;
    else if (exists == 1) {
        // Compare the entire canonical record, including the range and newline.
        // This rejects truncated sidecars and checksums copied from other parts.
        char actual[65], expected[160];
        if (hash_sha256_file(path, actual, error) != 0) result = -1;
        else {
            int count = snprintf(expected, sizeof(expected), "1 %" PRId64 " %" PRId64 " %s\n", start, end, actual);
            result = length == (size_t) count && memcmp(contents, expected, length) == 0;
            if (result) memcpy(output, actual, 65);
        }
    }
    free(contents);
    free(sidecar);
    return result;
}

// Hash the exact stream being copied, closing the gap between checking a
// piece and assembling it. Callers discard the assembly if verification fails.
int hash_checkpoint_append(FILE *output, const char *path, int64_t start, int64_t end, file_error_t *error) {
    FILE *input = file_open(path, "rb", error);
    if (input == NULL) return -1;
    char actual[65];
    int result = hash_stream(input, output, actual, error);
    if (fclose(input) != 0 && result == 0) result = fail(error, "Unable to close a checkpoint during assembly.");
    if (result != 0) return -1;
    char expected[160];
    int count = snprintf(expected, sizeof(expected), "1 %" PRId64 " %" PRId64 " %s\n", start, end, actual);
    char *sidecar = sidecar_path(path);
    if (sidecar == NULL) return fail(error, "Unable to allocate a checkpoint checksum path.");
    unsigned char *contents = NULL; size_t size = 0;
    result = file_read_all(sidecar, &contents, &size, error);
    if (result == 0 && (size != (size_t)count || memcmp(contents, expected, size)))
        result = fail(error, "Checkpoint data changed before assembly. Retry to repair the damaged piece.");
    free(contents); free(sidecar);
    return result;
}
