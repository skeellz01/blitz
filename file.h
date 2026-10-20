//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef BLITZ_FILE_H
#define BLITZ_FILE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    char message[256];
} file_error_t;
typedef struct file_lock file_lock_t;

// Paths are UTF-8. Returned strings and buffers belong to the caller (free them).
char* file_string_copy(const char *text);
char* file_join(const char *directory, const char *name);
char* file_absolute(const char *path);
int file_is_absolute(const char *path);
char* file_parent(const char *path);
int file_check_directory(const char *path, file_error_t *error);
char* file_download_name(const char *url);
// Keep an explicit original extension. For short/extensionless links, use the
// resolved filename when it supplies one, including a redirected .zip or .dmg.
char* file_download_name_resolved(const char *url, const char *effective_url);
char* file_numbered_name(const char *name, uint64_t number);
int file_default_directories(char **data, char **downloads, file_error_t *error);
FILE* file_open(const char *path, const char *mode, file_error_t *error);
int file_make_dirs(const char *path, file_error_t *error);
int file_exists(const char *path, file_error_t *error); // 1 exists, 0 missing, -1 error.
int file_size(const char *path, int64_t *size, file_error_t *error); // 1 means missing.
int file_sync(FILE *stream, file_error_t *error);
int file_remove(const char *path, file_error_t *error);
int file_remove_tree(const char *path, file_error_t *error);
// Reads are binary-safe, with an additional null terminator excluded from size.
int file_read_all(const char *path, unsigned char **data, size_t *size, file_error_t *error);
int file_write_atomic(const char *path, const void *data, size_t size, file_error_t *error);
int file_replace(const char *source, const char *destination, file_error_t *error);
int file_copy(const char *source, const char *destination, file_error_t *error);
int file_append(FILE *output, const char *source, file_error_t *error);
int file_compare(const char *first, const char *second, file_error_t *error); // 1 equal.
// source must be beside destination. Returns 1 for a collision; never overwrites.
int file_publish(const char *source, const char *destination, file_error_t *error);
// Keep this lock open for the session; process termination releases it automatically.
int file_lock_open(const char *path, file_lock_t **lock, file_error_t *error);
void file_lock_close(file_lock_t *lock);

#endif //BLITZ_FILE_H
