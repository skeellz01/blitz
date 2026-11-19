// Paths crossing module boundaries are UTF-8. This layer handles native path
// conversion and the filesystem ordering needed for crash recovery.
//
// Created by Usman Yusuf on 20/10/2026.
//

#ifndef _WIN32
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "file.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static int fail(file_error_t *error, const char *operation) {
    if (error != NULL) {
#ifdef _WIN32
        snprintf(error->message, sizeof(error->message), "%s (errno %d, Windows error %lu).",
                 operation, errno, (unsigned long) GetLastError());
#else
        snprintf(error->message, sizeof(error->message), "%s: %s", operation, strerror(errno));
#endif
    }
    return -1;
}

char* file_string_copy(const char *text) {
    if (text == NULL) text = "";
    size_t length = strlen(text);
    char *copy = malloc(length + 1);
    if (copy != NULL) memcpy(copy, text, length + 1);
    return copy;
}

static int path_separator(char character) {
#ifdef _WIN32
    return character == '/' || character == '\\';
#else
    return character == '/';
#endif
}

char* file_join(const char *directory, const char *name) {
    if (directory == NULL || name == NULL) return NULL;
    size_t left = strlen(directory), right = strlen(name);
    if (left > SIZE_MAX - right - 2) return NULL;
    char *path = malloc(left + right + 2);
    if (path != NULL) {
        memcpy(path, directory, left);
        if (left != 0 && !path_separator(directory[left - 1])) path[left++] = '/';
        memcpy(path + left, name, right + 1);
#ifdef _WIN32
        // Extended-length paths from GetFinalPathNameByHandleW require backslashes.
        for (char *part = path; *part; part++)
            if (*part == '/') *part = '\\';
#endif
    }
    return path;
}

#ifdef _WIN32
static wchar_t* wide_path(const char *path) {
    if (path == NULL) return NULL;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide = count > 0 ? malloc((size_t) count * sizeof(wchar_t)) : NULL;
    if (wide != NULL && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count)) {
        free(wide);
        wide = NULL;
    }
    return wide;
}

static char* utf8_path(const wchar_t *wide) {
    int count = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    char *text = count > 0 ? malloc((size_t) count) : NULL;
    if (text != NULL) WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, count, NULL, NULL);
    return text;
}
#endif

int file_is_absolute(const char *path) {
    if (path == NULL || *path == 0) return 0;
#ifdef _WIN32
    size_t length = strlen(path);
    return (length >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') ||
            (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':' && path_separator(path[2])) ||
           (length >= 3 && path_separator(path[0]) && path_separator(path[1]));
#else
    return *path == '/';
#endif
}

char* file_parent(const char *path) {
    if (!file_is_absolute(path)) return NULL;
    char *parent = file_string_copy(path);
    if (parent == NULL) return NULL;
    size_t length = strlen(parent);
    while (length > 1 && !path_separator(parent[length - 1])) length--;
    if (length > 1) length--;
#ifdef _WIN32
    if (length == 2 && parent[1] == ':') length++;
#endif
    parent[length] = 0;
    return parent;
}

int file_check_directory(const char *path, file_error_t *error) {
    if (!file_is_absolute(path)) { errno = EINVAL; return fail(error, "Directory must be absolute"); }
    if (file_make_dirs(path, error) != 0) return -1;
    // Exclusive creation avoids touching an existing file, including a symlink.
    // The session lock serializes callers; collisions just select another probe.
    for (unsigned i = 0; i < 1000; i++) {
        char name[64];
        snprintf(name, sizeof(name), ".blitz-write-check-%u.tmp", i);
        char *probe = file_join(path, name);
        if (probe == NULL) { errno = ENOMEM; return fail(error, "Unable to allocate directory check"); }
        FILE *stream = file_open(probe, "wbx", error);
        if (stream == NULL) {
            int collision = errno == EEXIST;
            free(probe);
            if (collision) continue;
            return -1;
        }
        int result = file_sync(stream, error);
        if (fclose(stream) != 0) result = fail(error, "Unable to close directory check");
        if (file_remove(probe, error) != 0) result = -1;
        free(probe);
        return result;
    }
    errno = EEXIST;
    return fail(error, "Unable to reserve a directory check file");
}

// Make a path independent of future working-directory changes. This does not
// resolve POSIX symlinks; service identity performs that stronger canonicalization.
char* file_absolute(const char *path) {
    if (path == NULL || *path == '\0') return NULL;
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    wchar_t *absolute = wide != NULL ? _wfullpath(NULL, wide, 0) : NULL;
    char *result = absolute != NULL ? utf8_path(absolute) : NULL;
    free(absolute);
    free(wide);
    return result;
#else
    if (*path == '/') return file_string_copy(path);
    size_t capacity = 256;
    char *cwd = NULL;
    for (;;) {
        cwd = malloc(capacity);
        if (cwd == NULL || getcwd(cwd, capacity) != NULL) break;
        free(cwd);
        cwd = NULL;
        if (errno != ERANGE || capacity > SIZE_MAX / 2) break;
        capacity *= 2;
    }
    char *result = cwd != NULL ? file_join(cwd, path) : NULL;
    free(cwd);
    return result;
#endif
}

FILE* file_open(const char *path, const char *mode, file_error_t *error) {
    FILE *stream = NULL;
    if (path == NULL || mode == NULL) {
        errno = EINVAL;
    } else {
#ifdef _WIN32
        wchar_t *wide = wide_path(path), *wide_mode = wide_path(mode);
        if (wide != NULL && wide_mode != NULL) stream = _wfopen(wide, wide_mode);
        free(wide);
        free(wide_mode);
#else
#ifdef __linux__
        // glibc and musl support 'e': set close-on-exec atomically so a concurrent
        // completion launcher cannot inherit worker files or keep them alive.
        char native_mode[16];
        size_t length = strlen(mode);
        if (length >= sizeof(native_mode) - 1) errno = EINVAL;
        else {
            memcpy(native_mode, mode, length);
            if (strchr(mode, 'e') == NULL) native_mode[length++] = 'e';
            native_mode[length] = 0;
            stream = fopen(path, native_mode);
        }
#else
        stream = fopen(path, mode);
#endif
#endif
    }
    if (stream == NULL) fail(error, "Unable to open file");
    return stream;
}

int file_exists(const char *path, file_error_t *error) {
    if (path == NULL) {
        errno = EINVAL;
        return fail(error, "Missing path");
    }
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    if (wide == NULL) return fail(error, "Invalid path");
    DWORD attributes = GetFileAttributesW(wide), code = GetLastError();
    free(wide);
    if (attributes != INVALID_FILE_ATTRIBUTES) return 1;
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return 0;
#else
    struct stat info;
    if (lstat(path, &info) == 0) return 1;
    if (errno == ENOENT || errno == ENOTDIR) return 0;
#endif
    return fail(error, "Unable to inspect path");
}

int file_size(const char *path, int64_t *size, file_error_t *error) {
    if (path == NULL || size == NULL) {
        errno = EINVAL;
        return fail(error, "Missing file size arguments");
    }
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    WIN32_FILE_ATTRIBUTE_DATA info;
    int ok = wide != NULL && GetFileAttributesExW(wide, GetFileExInfoStandard, &info);
    DWORD code = GetLastError();
    free(wide);
    if (!ok) {
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return 1;
        return fail(error, "Unable to inspect file");
    }
    uint64_t length = ((uint64_t) info.nFileSizeHigh << 32) | info.nFileSizeLow;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || length > INT64_MAX) {
        errno = EINVAL;
        return fail(error, "Expected a regular file with a supported size");
    }
    *size = (int64_t) length;
#else
    struct stat info;
    if (stat(path, &info) != 0) {
        if (errno == ENOENT) return 1;
        return fail(error, "Unable to inspect file");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0 || (uintmax_t) info.st_size > INT64_MAX) {
        errno = EINVAL;
        return fail(error, "Expected a regular file with a supported size");
    }
    *size = (int64_t) info.st_size;
#endif
    return 0;
}

static int make_directory(const char *path) {
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    int result = wide != NULL ? _wmkdir(wide) : -1;
    if (result != 0 && errno == EEXIST && wide != NULL) {
        DWORD attributes = GetFileAttributesW(wide);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) result = 0;
        else errno = ENOTDIR;
    }
    free(wide);
    return result;
#else
    int result = mkdir(path, 0700);
    if (result != 0 && errno == EEXIST) {
        struct stat info;
        if (stat(path, &info) == 0 && S_ISDIR(info.st_mode)) result = 0;
        else errno = ENOTDIR;
    }
    return result;
#endif
}

int file_make_dirs(const char *path, file_error_t *error) {
    char *copy = file_absolute(path);
    if (copy == NULL) return fail(error, "Unable to allocate directory path");
    size_t start = 1;
#ifdef _WIN32
    if (strlen(copy) >= 3 && copy[1] == ':') {
        start = 3;
    } else if (copy[0] == '\\' && copy[1] == '\\') {
        const char *server = strchr(copy + 2, '\\');
        const char *share = server != NULL ? strchr(server + 1, '\\') : NULL;
        start = share != NULL ? (size_t) (share - copy) + 1 : strlen(copy);
    }
#endif
    int result = 0;
    for (size_t i = start; ; i++) {
        if (path_separator(copy[i]) || copy[i] == '\0') {
            char separator = copy[i];
            copy[i] = '\0';
            if (make_directory(copy) != 0) {
                result = fail(error, "Unable to create directory");
                break;
            }
            copy[i] = separator;
            if (separator == '\0') break;
        }
    }
    free(copy);
    return result;
}

int file_sync(FILE *stream, file_error_t *error) {
    if (stream == NULL || fflush(stream) != 0) return fail(error, "Unable to flush file");
#ifdef _WIN32
    if (_commit(_fileno(stream)) != 0) {
#else
    if (fsync(fileno(stream)) != 0) {
#endif
        return fail(error, "Unable to sync file");
    }
    return 0;
}

// Syncing file contents does not persist a renamed directory entry on POSIX.
// Callers need both steps before reporting a replacement as durable.
static int sync_parent(const char *path, file_error_t *error) {
#ifdef _WIN32
    (void) path;
    (void) error;
    return 0;
#else
    char *parent = file_string_copy(path);
    if (parent == NULL) return fail(error, "Unable to allocate parent path");
    char *slash = strrchr(parent, '/');
    if (slash == parent) slash[1] = '\0';
    else if (slash != NULL) *slash = '\0';
    else strcpy(parent, ".");
    int descriptor = open(parent, O_RDONLY | O_CLOEXEC);
    free(parent);
    if (descriptor < 0) return fail(error, "Unable to open parent directory");
    int synced = fsync(descriptor), closed = close(descriptor);
    return synced == 0 && closed == 0 ? 0 : fail(error, "Unable to sync parent directory");
#endif
}

int file_replace(const char *source, const char *destination, file_error_t *error) {
#ifdef _WIN32
    wchar_t *from = wide_path(source), *to = wide_path(destination);
    int ok = from != NULL && to != NULL && MoveFileExW(from, to,
             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    free(from);
    free(to);
    if (!ok) {
#else
    if (rename(source, destination) != 0) {
#endif
        return fail(error, "Unable to replace file");
    }
    return sync_parent(destination, error);
}

int file_publish(const char *source, const char *destination, file_error_t *error) {
#ifdef _WIN32
    wchar_t *from = wide_path(source), *to = wide_path(destination);
    int ok = from != NULL && to != NULL && MoveFileExW(from, to, MOVEFILE_WRITE_THROUGH);
    DWORD code = GetLastError();
    free(from);
    free(to);
    if (!ok) {
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) return 1;
        return fail(error, "Unable to publish file");
    }
#else
    // Unlike rename(), link() creates a destination exclusively. The temporary
    // file is beside its target, so both names refer to the same filesystem.
    if (link(source, destination) != 0) return errno == EEXIST ? 1 : fail(error, "Unable to publish file");
    if (sync_parent(destination, error) != 0 || unlink(source) != 0) {
        return fail(error, "Unable to finish publication");
    }
#endif
    return sync_parent(destination, error);
}

int file_remove(const char *path, file_error_t *error) {
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    int result = wide != NULL ? _wremove(wide) : -1;
    free(wide);
#else
    int result = unlink(path);
#endif
    return result == 0 || errno == ENOENT ? 0 : fail(error, "Unable to remove file");
}

int file_append(FILE *output, const char *source, file_error_t *error) {
    if (output == NULL || source == NULL) { errno = EINVAL; return fail(error, "Missing copy arguments"); }
    FILE *input = file_open(source, "rb", error);
    if (input == NULL) return -1;
    unsigned char buffer[65536];
    size_t count;
    int result = 0;
    while ((count = fread(buffer, 1, sizeof(buffer), input)) != 0) {
        if (fwrite(buffer, 1, count, output) != count) {
            result = fail(error, "Unable to write file data");
            break;
        }
        if (count < sizeof(buffer)) break;
    }
    if (ferror(input)) result = fail(error, "Unable to read file data");
    if (fclose(input) != 0) result = fail(error, "Unable to close input file");
    return result;
}

int file_copy(const char *source, const char *destination, file_error_t *error) {
    if (source == NULL || destination == NULL || strcmp(source, destination) == 0) {
        errno = EINVAL;
        return fail(error, "Distinct source and destination paths are required");
    }
    FILE *output = file_open(destination, "wb", error);
    if (output == NULL) return -1;
    int result = file_append(output, source, error);
    if (result == 0) result = file_sync(output, error);
    if (fclose(output) != 0) result = fail(error, "Unable to close output file");
    return result;
}

int file_compare(const char *first, const char *second, file_error_t *error) {
    FILE *left = file_open(first, "rb", error);
    FILE *right = left != NULL ? file_open(second, "rb", error) : NULL;
    if (right == NULL) {
        if (left != NULL) fclose(left);
        return -1;
    }
    unsigned char a[65536], b[65536];
    int equal = 1;
    for (;;) {
        size_t na = fread(a, 1, sizeof(a), left), nb = fread(b, 1, sizeof(b), right);
        if (ferror(left) || ferror(right)) {
            equal = fail(error, "Unable to compare files");
            break;
        }
        if (na != nb || memcmp(a, b, na) != 0) { equal = 0; break; }
        if (na < sizeof(a) || nb < sizeof(b)) break;
    }
    int closed_left = fclose(left), closed_right = fclose(right);
    if (closed_left != 0 || closed_right != 0) equal = fail(error, "Unable to close compared files");
    return equal;
}

int file_read_all(const char *path, unsigned char **data, size_t *size, file_error_t *error) {
    if (data == NULL || size == NULL) { errno = EINVAL; return fail(error, "Missing read output"); }
    FILE *input = file_open(path, "rb", error);
    if (input == NULL) return -1;
    size_t used = 0, capacity = 4096;
    unsigned char *buffer = malloc(capacity);
    int result = buffer != NULL ? 0 : fail(error, "Unable to allocate read buffer");
    while (result == 0) {
        if (used == capacity - 1) {
            unsigned char *grown = capacity <= SIZE_MAX / 2 ? realloc(buffer, capacity * 2) : NULL;
            if (grown == NULL) { result = fail(error, "File is too large to read"); break; }
            buffer = grown;
            capacity *= 2;
        }
        size_t wanted = capacity - used - 1;
        size_t count = fread(buffer + used, 1, wanted, input);
        used += count;
        if (count < wanted) {
            if (ferror(input)) result = fail(error, "Unable to read file");
            break;
        }
    }
    if (fclose(input) != 0) result = fail(error, "Unable to close read file");
    if (result != 0) { free(buffer); return -1; }
    buffer[used] = 0;
    *data = buffer;
    *size = used;
    return 0;
}

// Keep the old snapshot until the temporary is written, flushed, and closed.
// The shared .tmp name assumes callers serialize writes to the same target.
int file_write_atomic(const char *path, const void *data, size_t size, file_error_t *error) {
    if (path == NULL || (size != 0 && data == NULL) || strlen(path) > SIZE_MAX - 5) {
        errno = EINVAL;
        return fail(error, "Invalid atomic write arguments");
    }
    char *temporary = malloc(strlen(path) + 5);
    if (temporary == NULL) return fail(error, "Unable to allocate temporary path");
    sprintf(temporary, "%s.tmp", path);
    FILE *output = file_open(temporary, "wb", error);
    int result = -1;
    if (output != NULL) {
        result = size == 0 || fwrite(data, 1, size, output) == size ? 0 : fail(error, "Unable to write temporary file");
        if (result == 0) result = file_sync(output, error);
        if (fclose(output) != 0) result = fail(error, "Unable to close temporary file");
        if (result == 0) result = file_replace(temporary, path, error);
    }
    free(temporary);
    return result;
}

struct file_lock {
#ifdef _WIN32
    HANDLE handle;
#else
    int descriptor;
#endif
};

int file_lock_open(const char *path, file_lock_t **lock, file_error_t *error) {
    if (path == NULL || lock == NULL) { errno = EINVAL; return fail(error, "Missing lock arguments"); }
    *lock = NULL;
    file_lock_t *held = malloc(sizeof(file_lock_t));
    if (held == NULL) return fail(error, "Unable to allocate history lock");
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    held->handle = wide != NULL ? CreateFileW(wide, GENERIC_READ | GENERIC_WRITE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL) : INVALID_HANDLE_VALUE;
    free(wide);
    OVERLAPPED position = {0};
    if (held->handle == INVALID_HANDLE_VALUE ||
        !LockFileEx(held->handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &position)) {
        if (held->handle != INVALID_HANDLE_VALUE) CloseHandle(held->handle);
#else
    held->descriptor = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (held->descriptor < 0 || flock(held->descriptor, LOCK_EX | LOCK_NB) != 0) {
        if (held->descriptor >= 0) close(held->descriptor);
#endif
        free(held);
        return fail(error, "History is in use or cannot be locked");
    }
    *lock = held;
    return 0;
}

void file_lock_close(file_lock_t *lock) {
    if (lock == NULL) return;
#ifdef _WIN32
    CloseHandle(lock->handle);
#else
    close(lock->descriptor);
#endif
    free(lock);
}

// Inspect links as links rather than descending into their targets, so cleanup
// of checkpoint directories cannot intentionally traverse a linked directory tree.
int file_remove_tree(const char *path, file_error_t *error) {
    int exists = file_exists(path, error);
    if (exists <= 0) return exists;
#ifdef _WIN32
    wchar_t *wide = wide_path(path);
    DWORD attributes = wide != NULL ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    if (attributes == INVALID_FILE_ATTRIBUTES) { free(wide); return fail(error, "Unable to inspect cleanup path"); }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        int ok = attributes & FILE_ATTRIBUTE_DIRECTORY ? RemoveDirectoryW(wide) : DeleteFileW(wide);
        free(wide);
        return ok ? 0 : fail(error, "Unable to remove cleanup path");
    }
    char *pattern = file_join(path, "*");
    wchar_t *wide_pattern = pattern != NULL ? wide_path(pattern) : NULL;
    WIN32_FIND_DATAW entry;
    HANDLE search = wide_pattern != NULL ? FindFirstFileW(wide_pattern, &entry) : INVALID_HANDLE_VALUE;
    free(pattern);
    free(wide_pattern);
    int result = 0;
    if (search == INVALID_HANDLE_VALUE) result = fail(error, "Unable to enumerate cleanup directory");
    else {
        do {
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) continue;
            char *name = utf8_path(entry.cFileName);
            char *child = name != NULL ? file_join(path, name) : NULL;
            if (child == NULL || file_remove_tree(child, error) != 0) result = -1;
            free(name);
            free(child);
            if (result != 0) break;
        } while (FindNextFileW(search, &entry));
        FindClose(search);
    }
    if (result == 0 && !RemoveDirectoryW(wide)) result = fail(error, "Unable to remove directory");
    free(wide);
    return result;
#else
    struct stat info;
    if (lstat(path, &info) != 0) return fail(error, "Unable to inspect cleanup path");
    if (!S_ISDIR(info.st_mode)) return file_remove(path, error);
    DIR *directory = opendir(path);
    if (directory == NULL) return fail(error, "Unable to enumerate cleanup directory");
    int result = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char *child = file_join(path, entry->d_name);
        if (child == NULL || file_remove_tree(child, error) != 0) result = -1;
        free(child);
        if (result != 0) break;
        errno = 0;
    }
    if (result == 0 && errno != 0) result = fail(error, "Unable to read cleanup directory");
    if (closedir(directory) != 0 || (result == 0 && rmdir(path) != 0)) result = fail(error, "Unable to remove directory");
    return result;
#endif
}

static int hex_digit(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

// Treat URL-derived names as a single portable basename: decoded separators,
// control bytes, trailing dots/spaces, and Windows device names need sanitizing.
static char* download_name(const char *url, int *fallback) {
    *fallback = 0;
    const char *scheme = url != NULL ? strstr(url, "://") : NULL;
    const char *path = scheme != NULL ? strpbrk(scheme + 3, "/?#") : NULL;
    if (path == NULL || *path != '/') { *fallback = 1; return file_string_copy("download.bin"); }
    const char *end = path + strcspn(path, "?#"), *name = path;
    for (const char *cursor = path; cursor != end; cursor++) if (*cursor == '/') name = cursor + 1;
    char *result = malloc((size_t) (end - name) + 2);
    if (result == NULL) return NULL;
    size_t used = 0;
    while (name != end) {
        unsigned char character = (unsigned char) *name++;
        if (character == '%' && end - name >= 2 && hex_digit(name[0]) >= 0 && hex_digit(name[1]) >= 0) {
            character = (unsigned char) (hex_digit(name[0]) * 16 + hex_digit(name[1]));
            name += 2;
        }
        result[used++] = character < 32 || character == 127 || strchr("<>:\"/\\|?*", character) != NULL ? '_' : (char) character;
    }
    while (used != 0 && (result[used - 1] == '.' || result[used - 1] == ' ')) used--;
    if (used > 180) {
        used = 180;
        while (used != 0 && ((unsigned char) result[used] & 0xc0) == 0x80) used--;
    }
    result[used] = '\0';
    char stem[5] = {0};
    size_t stem_length = 0;
    while (stem_length < used && result[stem_length] != '.') stem_length++;
    for (size_t i = 0; i < used && i < stem_length && i < 4; i++) {
        char c = result[i];
        stem[i] = c >= 'a' && c <= 'z' ? (char) (c - 'a' + 'A') : c;
    }
    if ((stem_length == 3 && (strcmp(stem, "CON") == 0 || strcmp(stem, "PRN") == 0 || strcmp(stem, "AUX") == 0 || strcmp(stem, "NUL") == 0)) ||
        (stem_length == 4 && (strncmp(stem, "COM", 3) == 0 || strncmp(stem, "LPT", 3) == 0) && stem[3] >= '1' && stem[3] <= '9')) {
        memmove(result + 1, result, used + 1);
        result[0] = '_';
    }
    if (*result == '\0') { free(result); *fallback = 1; return file_string_copy("download.bin"); }
    return result;
}

char* file_download_name(const char *url) {
    int fallback;
    return download_name(url, &fallback);
}

char* file_download_name_resolved(const char *url, const char *effective_url) {
    int fallback;
    char *original = download_name(url, &fallback);
    if (original == NULL || effective_url == NULL || *effective_url == '\0') return original;
    const char *extension = strrchr(original, '.');
    if (!fallback && extension != NULL && extension != original && extension[1] != '\0') return original;
    char *resolved = download_name(effective_url, &fallback);
    if (resolved == NULL) { free(original); return NULL; }
    extension = strrchr(resolved, '.');
    if (!fallback && extension != NULL && extension != resolved && extension[1] != '\0') {
        free(original);
        return resolved;
    }
    free(resolved);
    return original;
}

char* file_numbered_name(const char *name, uint64_t number) {
    if (name == NULL) return NULL;
    if (number == 0) return file_string_copy(name);
    const char *extension = strrchr(name, '.');
    if (extension == NULL || extension == name) extension = name + strlen(name);
    size_t stem = (size_t) (extension - name), length = strlen(name);
    if (length > SIZE_MAX - 32 || stem > INT32_MAX) return NULL;
    char *result = malloc(length + 32);
    if (result != NULL) snprintf(result, length + 32, "%.*s (%" PRIu64 ")%s", (int) stem, name, number, extension);
    return result;
}

#ifndef _WIN32
static char* home_directory(void) {
    const char *home = getenv("HOME");
    if (home == NULL || *home != '/') {
        struct passwd *user = getpwuid(getuid());
        home = user != NULL ? user->pw_dir : NULL;
    }
    return home != NULL ? file_string_copy(home) : NULL;
}
#ifndef __APPLE__
// Read the small XDG setting directly. Expand only the supported $HOME form;
// this configuration is data and must never be evaluated by a shell.
static char* linux_downloads(const char *home) {
    const char *config = getenv("XDG_CONFIG_HOME");
    char *directory = config != NULL && *config == '/' ? file_string_copy(config) : file_join(home, ".config");
    char *path = directory != NULL ? file_join(directory, "user-dirs.dirs") : NULL;
    free(directory);
    unsigned char *text = NULL;
    size_t length = 0;
    char *result = NULL;
    if (path != NULL && file_read_all(path, &text, &length, NULL) == 0) {
        char *line = (char *) text;
        while (*line != '\0') {
            char *end = strchr(line, '\n');
            if (end != NULL) *end = '\0';
            while (*line == ' ' || *line == '\t') line++;
            const char *prefix = "XDG_DOWNLOAD_DIR=\"";
            if (strncmp(line, prefix, strlen(prefix)) == 0) {
                char *value = line + strlen(prefix), *cursor = value;
                char *decoded = malloc(strlen(value) + 1);
                size_t used = 0;
                if (decoded != NULL) {
                    while (*cursor != '\0' && *cursor != '"') {
                        if (*cursor == '\\' && cursor[1] != '\0') cursor++;
                        decoded[used++] = *cursor++;
                    }
                    decoded[used] = '\0';
                    if (*cursor == '"') {
                        if (strncmp(decoded, "$HOME/", 6) == 0) result = file_join(home, decoded + 6);
                        else if (strcmp(decoded, "$HOME") == 0) result = file_string_copy(home);
                        else if (*decoded == '/') result = file_string_copy(decoded);
                    }
                    free(decoded);
                }
                break;
            }
            if (end == NULL) break;
            line = end + 1;
        }
    }
    free(text);
    free(path);
    return result != NULL ? result : file_join(home, "Downloads");
}
#endif
#endif

int file_default_directories(char **data, char **downloads, file_error_t *error) {
    if (data == NULL || downloads == NULL) { errno = EINVAL; return fail(error, "Missing directory outputs"); }
    *data = NULL;
    *downloads = NULL;
#ifdef _WIN32
    PWSTR local = NULL, target = NULL;
    HRESULT first = SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local);
    HRESULT second = SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &target);
    char *base = SUCCEEDED(first) ? utf8_path(local) : NULL;
    *data = base != NULL ? file_join(base, "Blitz") : NULL;
    *downloads = SUCCEEDED(second) ? utf8_path(target) : NULL;
    free(base);
    CoTaskMemFree(local);
    CoTaskMemFree(target);
#else
    char *home = home_directory();
    if (home != NULL) {
#ifdef __APPLE__
        *data = file_join(home, "Library/Application Support/Blitz");
        *downloads = file_join(home, "Downloads");
#else
        const char *xdg = getenv("XDG_DATA_HOME");
        char *base = xdg != NULL && *xdg == '/' ? file_string_copy(xdg) : file_join(home, ".local/share");
        *data = base != NULL ? file_join(base, "blitz") : NULL;
        *downloads = linux_downloads(home);
        free(base);
#endif
        free(home);
    }
#endif
    if (*data == NULL || *downloads == NULL) {
        free(*data);
        free(*downloads);
        *data = NULL;
        *downloads = NULL;
        return fail(error, "Unable to resolve user directories");
    }
    return 0;
}
