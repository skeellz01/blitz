#include "update.h"
#include "file.h"
#include "ipc.h"
#include <stdlib.h>
#include <string.h>

static char *helper_path(void) {
    char *exe = ipc_executable();
    char *dir = exe ? file_parent(exe) : NULL;
    free(exe);
    if (!dir) return NULL;
    char *path = file_join(dir, "blitz-updater-" BLITZ_VERSION
#ifdef _WIN32
                                ".exe"
#endif
    );
    free(dir);
    if (path && file_exists(path, NULL) != 1) {
        free(path);
        return NULL;
    }
    return path;
}

int update_supported(void) {
    char *path = helper_path();
    int found = path != NULL;
    free(path);
    return found;
}

static uint64_t next_check;

void update_check(const char *data) {
    next_check = actions_monotonic_ms() + 24ULL * 60 * 60 * 1000;
    char *exe = helper_path();
    if (exe && data) {
        const char *args[] = {exe, "auto", data, NULL};
        ipc_launch(args, 1, NULL);
    }
    free(exe);
}

// The only value accepted from the helper's cache is a short display tag.
// Never execute a command, follow a URL, or install from cached metadata.
const char *update_available(const char *data) {
    static char tag[40];
    static uint64_t next;
    uint64_t now = actions_monotonic_ms();
    if (now < next) return tag;
    next = now + 1000;
    if (next_check && now >= next_check) update_check(data);
    tag[0] = 0;
    if (!data) return tag;
    char *path = file_join(data, "update-available-" BLITZ_VERSION);
    FILE *f = path ? file_open(path, "rb", NULL) : NULL;
    free(path);
    if (!f) return tag;
    size_t len = fread(tag, 1, sizeof(tag)-1, f);
    int bad = ferror(f) || !feof(f);
    fclose(f);
    tag[len] = 0;
    if (bad || len < 6 || tag[0] != 'v' || strspn(tag+1,"0123456789.") != len-1)
        tag[0] = 0;
    return tag;
}

int update_review(const downloader_config_t *cfg, const char *mode, int interface_mode, int standalone) {
    char *exe = helper_path();
    if (!exe) {
        fputs("Blitz updater unavailable. Install the complete release from https://github.com/skeellz01/blitz/releases/latest\n", stderr);
        return EXIT_FAILURE;
    }
    downloader_error_t error = {0};
    char *data = ipc_data_directory(cfg, &error);
    const char *args[11] = {exe, mode, data, "--data-dir", data};
    int n = 5;
    if (cfg->downloads_directory) {
        args[n++] = "--downloads-dir";
        args[n++] = cfg->downloads_directory;
    }
    if (interface_mode) args[n++] = interface_mode == 1 ? "--tui" : "--console";
    if (standalone) args[n++] = "--standalone";
    fflush(NULL);
    int rc = !data || ipc_launch(args, 0, &error);
    if (rc) fprintf(stderr, "Blitz updater: %s\n", error.message);
    free(data);
    free(exe);
    return rc ? EXIT_FAILURE : EXIT_SUCCESS;
}
