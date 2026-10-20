#ifndef BLITZ_HASH_H
#define BLITZ_HASH_H

#include "file.h"

#define HASH_SHA256_LENGTH 64

// Hashing reads from the current stream position. The caller owns the stream.
int hash_sha256_stream(FILE *input, char output[65], file_error_t *error);
int hash_sha256_file(const char *path, char output[65], file_error_t *error);
int hash_sha256_valid(const char *text);
int hash_sha256_base64(const char *text, size_t length, char output[65]);

// Sidecars bind the hash to the exact inclusive range, not just its filename.
// Check returns 1 verified, 0 missing/malformed/mismatched, -1 on an I/O error.
int hash_checkpoint_save(const char *path, int64_t start, int64_t end,
                         char output[65], file_error_t *error);
// Hash the exact bytes copied into assembly and compare their sidecar. On
// failure the caller must discard its temporary assembly file.
int hash_checkpoint_append(FILE *output, const char *path, int64_t start, int64_t end, file_error_t *error);
int hash_checkpoint_check(const char *path, int64_t start, int64_t end,
                          char output[65], file_error_t *error);
#endif
