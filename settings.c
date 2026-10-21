// Persistent preferences are separate from per-run power-action authorization.
// Saving a shutdown/restart preference never grants permission to execute it.
#include "settings.h"
#include "file.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int fail(settings_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

const char* settings_action_name(completion_action_t action) {
    static const char *names[] = {"Do nothing", "Open file", "Shut down", "Restart"};
    return action >= SETTINGS_ACTION_NONE && action <= SETTINGS_ACTION_RESTART ? names[action] : "Invalid action";
}

void settings_clear(settings_t *settings) {
    if (settings == NULL) return;
    free(settings->download_directory);
    memset(settings, 0, sizeof(*settings));
}

int settings_copy(settings_t *output, const settings_t *settings, settings_error_t *error) {
    if (output == NULL || settings == NULL || settings->download_directory == NULL)
        return fail(error, "Settings and an empty output are required.");
    settings_t copy = {file_string_copy(settings->download_directory), settings->completion_action};
    if (copy.download_directory == NULL) return fail(error, "Unable to copy settings.");
    *output = copy;
    return 0;
}

int settings_defaults(settings_t *settings, settings_error_t *error) {
    if (settings == NULL) return fail(error, "A settings output is required.");
    char *data = NULL, *downloads = NULL;
    file_error_t detail = {0};
    int result = file_default_directories(&data, &downloads, &detail);
    free(data);
    if (result != 0) return fail(error, detail.message);
    settings->download_directory = downloads;
    settings->completion_action = SETTINGS_ACTION_NONE;
    return 0;
}

// Reject invalid UTF-8 rather than writing a file another platform cannot read.
static int valid_utf8(const unsigned char *text) {
    while (*text != 0) {
        uint32_t value = *text++;
        if (value < 128) continue;
        unsigned count;
        uint32_t minimum;
        if (value >= 0xc2 && value <= 0xdf) { count = 1; minimum = 128; value &= 31; }
        else if (value >= 0xe0 && value <= 0xef) { count = 2; minimum = 2048; value &= 15; }
        else if (value >= 0xf0 && value <= 0xf4) { count = 3; minimum = 65536; value &= 7; }
        else return 0;
        while (count-- != 0) {
            if (*text < 0x80 || *text > 0xbf) return 0;
            value = (value << 6) | (*text++ & 63);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return 0;
    }
    return 1;
}

static int valid_values(const settings_t *settings, settings_error_t *error) {
    if (settings == NULL || !file_is_absolute(settings->download_directory) ||
        !valid_utf8((const unsigned char *) settings->download_directory))
        return fail(error, "The download directory must be an absolute UTF-8 path.");
    if (settings->completion_action < SETTINGS_ACTION_NONE || settings->completion_action > SETTINGS_ACTION_RESTART)
        return fail(error, "Unknown on-complete action.");
    return 0;
}

int settings_validate(const settings_t *settings, settings_error_t *error) {
    if (valid_values(settings, error) != 0) return -1;
    file_error_t detail = {0};
    if (file_check_directory(settings->download_directory, &detail) != 0) return fail(error, detail.message);
    return 0;
}

// Only the directory is quoted. Backslashes, quotes, and line breaks are escaped,
// so a Windows path or an unusual POSIX filename remains one INI value.
int settings_save(const char *path, const settings_t *settings, settings_error_t *error) {
    if (path == NULL) return fail(error, "A settings path is required.");
    if (settings_validate(settings, error) != 0) return -1;
    size_t length = strlen(settings->download_directory);
    if (length > (SIZE_MAX - 128) / 2) return fail(error, "Settings path is too long.");
    size_t capacity = length * 2 + 128;
    char *text = malloc(capacity);
    if (text == NULL) return fail(error, "Unable to allocate settings text.");
    size_t used = (size_t) snprintf(text, capacity, "version=1\ndownload_directory=\"");
    for (const char *p = settings->download_directory; *p != 0; p++) {
        if (*p == '\\' || *p == '"') { text[used++] = '\\'; text[used++] = *p; }
        else if (*p == '\n' || *p == '\r' || *p == '\t') {
            text[used++] = '\\'; text[used++] = *p == '\n' ? 'n' : *p == '\r' ? 'r' : 't';
        } else text[used++] = *p;
    }
    used += (size_t) snprintf(text + used, capacity - used, "\"\ncompletion_action=%d\n", (int) settings->completion_action);
    file_error_t detail = {0};
    int result = file_write_atomic(path, text, used, &detail);
    free(text);
    return result == 0 ? 0 : fail(error, detail.message);
}

static char* unquote(const char *text) {
    if (*text++ != '"') return NULL;
    char *result = malloc(strlen(text) + 1);
    if (result == NULL) return NULL;
    size_t used = 0;
    while (*text != 0 && *text != '"') {
        char c = *text++;
        if (c == '\\') {
            c = *text++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c != '\\' && c != '"') { free(result); return NULL; }
        }
        result[used++] = c;
    }
    if (*text != '"' || text[1] != 0) { free(result); return NULL; }
    result[used] = 0;
    return result;
}

// Parse into a separate candidate and require each supported key exactly once.
// Corruption is reported without replacing the file or the caller's current settings.
int settings_load(const char *path, settings_t *settings, settings_error_t *error) {
    if (path == NULL || settings == NULL) return fail(error, "A settings path and output are required.");
    file_error_t detail = {0};
    int exists = file_exists(path, &detail);
    if (exists == 0) return settings_defaults(settings, error);
    if (exists < 0) return fail(error, detail.message);
    unsigned char *buffer = NULL;
    size_t length = 0;
    if (file_read_all(path, &buffer, &length, &detail) != 0) return fail(error, detail.message);
    settings_t parsed = {0};
    unsigned seen = 0;
    int bad = memchr(buffer, 0, length) != NULL || !valid_utf8(buffer);
    char *line = (char *) buffer;
    while (!bad && *line != 0) {
        char *end = strchr(line, '\n');
        char *next = end != NULL ? end + 1 : line + strlen(line);
        if (end != NULL) *end = 0;
        size_t size = strlen(line);
        if (size > 0 && line[size - 1] == '\r') line[size - 1] = 0;
        if (*line == 0 || *line == '#' || *line == ';') { line = next; continue; }
        if (strcmp(line, "version=1") == 0 && !(seen & 1)) seen |= 1;
        else if (strncmp(line, "download_directory=", 19) == 0 && !(seen & 2)) {
            parsed.download_directory = unquote(line + 19);
            if (parsed.download_directory == NULL) bad = 1;
            seen |= 2;
        } else if (strncmp(line, "completion_action=", 18) == 0 && !(seen & 4) &&
                   strlen(line + 18) == 1 && line[18] >= '0' && line[18] <= '3') {
            parsed.completion_action = (completion_action_t) (line[18] - '0');
            seen |= 4;
        } else bad = 1;
        line = next;
    }
    free(buffer);
    if (bad || seen != 7 || valid_values(&parsed, NULL) != 0) {
        settings_clear(&parsed);
        return fail(error, "Malformed or unsupported settings.ini; the file has been preserved.");
    }
    *settings = parsed;
    return 0;
}
