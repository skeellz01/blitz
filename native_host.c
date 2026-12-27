// Chromium owns this short-lived adapter; the background service owns downloads.
// Only browser handoff and scoped queue operations cross this boundary, never terminal power controls.
#include "service.h"
#include "update.h"
#include "file.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#define NATIVE_LIMIT (1024u * 1024u)
static cJSON *failure(const char *message) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "version", BRIDGE_VERSION);
    cJSON_AddBoolToObject(j, "ok", 0);
    cJSON_AddStringToObject(j, "error", message);
    return j;
}
// stdout belongs exclusively to the framing protocol. A log line or newline
// translation here would corrupt Chromium's next message-length prefix.
static int send_response(cJSON *j) {
    char *text = cJSON_PrintUnformatted(j);
    if (!text)
        return -1;
    size_t size = strlen(text);
    uint32_t length = (uint32_t)size;
    int rc = size > NATIVE_LIMIT || fwrite(&length, 1, sizeof(length), stdout) != sizeof(length) ||
                     fwrite(text, 1, size, stdout) != size || fflush(stdout)
                 ? -1
                 : 0;
    free(text);
    return rc;
}
static int valid_origin(const char *s) {
    if (!s || strlen(s) != 52 || strncmp(s, "chrome-extension://", 19) || s[51] != '/')
        return 0;
    for (int i = 19; i < 51; i++)
        if (s[i] < 'a' || s[i] > 'p')
            return 0;
    return 1;
}
static int run(int argc, char **argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const char *origin = NULL, *config_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc)
            config_path = argv[++i];
        else if (valid_origin(argv[i]) && !origin)
            origin = argv[i];
        else if (strncmp(argv[i], "--parent-window=", 16)) {
            fprintf(stderr, "Invalid native-host argument.\n");
            return 1;
        }
    }
    char *default_data = NULL, *default_downloads = NULL, *owned_path = NULL;
    file_error_t f = {0};
    if (!config_path && !file_default_directories(&default_data, &default_downloads, &f)) {
        owned_path = file_join(default_data, "browser-bridge.json");
        config_path = owned_path;
    }
    free(default_data);
    free(default_downloads);
    unsigned char *bytes = NULL;
    size_t size = 0;
    cJSON *config = NULL;
    if (config_path && !file_read_all(config_path, &bytes, &size, &f) && size <= 65536)
        config = bj_parse((char *)bytes, size);
    free(bytes);
    free(owned_path);
    const char *exe = bj_string(config, "blitz_executable"), *data = bj_string(config, "data_directory");
    const cJSON *allowed = cJSON_GetObjectItemCaseSensitive(config, "allowed_origins"), *item;
    int authorized = 0;
    cJSON_ArrayForEach(item, allowed) if (cJSON_IsString(item) && origin &&
                                          !strcmp(item->valuestring, origin)) authorized = 1;
    downloader_config_t cfg = {0};
    cfg.data_directory = data;
    cfg.downloads_directory = bj_string(config, "downloads_directory");
    const cJSON *config_version = cJSON_GetObjectItemCaseSensitive(config, "version");
    // Check the calling origin against the shared registration as well as the
    // browser manifest, before starting or contacting any downloader service.
    int configured = cJSON_IsNumber(config_version) && config_version->valuedouble == BRIDGE_VERSION &&
                     authorized && exe && file_is_absolute(exe) && data && file_is_absolute(data) &&
                     (!cfg.downloads_directory || file_is_absolute(cfg.downloads_directory));
    int status = 0, checked_updates = 0;
    for (;;) {
        uint32_t length = 0;
        size_t read = fread(&length, 1, sizeof(length), stdin);
        if (!read && feof(stdin))
            break;
        if (read != sizeof(length) || !length || length > NATIVE_LIMIT) {
            fprintf(stderr, "Invalid native message length.\n");
            status = 1;
            break;
        }
        char *text = malloc((size_t)length + 1);
        if (!text) {
            status = 1;
            break;
        }
        if (fread(text, 1, length, stdin) != length) {
            free(text);
            status = 1;
            break;
        }
        text[length] = 0;
        cJSON *request = bj_parse(text, length);
        free(text);
        cJSON *reply = NULL;
        const char *op = bj_string(request, "op");
        if (!configured)
            reply = failure(
                "Native bridge is not configured for this extension. Open Blitz's Browser integration and choose Add extension.");
        else if (!request || !op ||
                 (strcmp(op, "ping") && strcmp(op, "prepare") && strcmp(op, "commit") &&
                  strcmp(op, "abort") && strcmp(op, "lookup") && strcmp(op, "browser_queue") &&
                  strcmp(op, "browser_pause") && strcmp(op, "browser_resume") && strcmp(op, "browser_cancel")))
            reply = failure("Unsupported native bridge operation.");
        else {
            downloader_error_t e = {0};
            char *dir = blitz_service_connect(&cfg, exe, 1, &e);
            if (dir) {
                reply = blitz_rpc(dir, request, &e);
                if (reply && !strcmp(op, "browser_queue")) {
                    if (!checked_updates) {
                        update_check(dir);
                        checked_updates = 1;
                    }
                    const char *tag = update_available(dir);
                    if (*tag) cJSON_AddStringToObject(reply, "desktopUpdate", tag);
                }
                free(dir);
            }
            if (!reply)
                reply = failure(e.message);
        }
        if (send_response(reply)) {
            status = 1;
            cJSON_Delete(request);
            cJSON_Delete(reply);
            break;
        }
        cJSON_Delete(request);
        cJSON_Delete(reply);
    }
    cJSON_Delete(config);
    return status;
}

int main(int argc, char **argv) { return ipc_main(run, argc, argv); }
