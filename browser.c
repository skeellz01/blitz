// Register the native bridge before opening the browser. Browser approval and
// extension loading stay in the browser; Blitz never edits profile preferences.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "browser.h"
#include "browser_release.h"
#include "file.h"
#include "ipc.h"
#include "bridge_json.h"
#include <openssl/evp.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <wchar.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#define HOST_NAME "com.blitz.downloads"
static const char *names[] = {"Google Chrome", "Chromium", "Brave", "Microsoft Edge"};
static const char *pages[] = {"chrome://extensions/", "chrome://extensions/", "brave://extensions/", "edge://extensions/"};
const char *browser_name(browser_t b) { return b >= 0 && b < BROWSER_COUNT ? names[b] : "Unknown browser"; }
const char *browser_extensions_page(browser_t b) { return b >= 0 && b < BROWSER_COUNT ? pages[b] : NULL; }
const char *browser_store_url(browser_t b) {
    if (b < 0 || b >= BROWSER_COUNT)
        return NULL;
    if (b == BROWSER_EDGE)
        return *BLITZ_EDGE_EXTENSION_ID ? "https://microsoftedge.microsoft.com/addons/detail/" BLITZ_EDGE_EXTENSION_ID : NULL;
    return *BLITZ_CHROME_EXTENSION_ID ? "https://chromewebstore.google.com/detail/" BLITZ_CHROME_EXTENSION_ID : NULL;
}
static int fail(downloader_error_t *e, const char *s) {
    if (e) snprintf(e->message, sizeof(e->message), "%s", s);
    return -1;
}
#ifdef _WIN32
static wchar_t *wide(const char *s) {
    int n = s ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0) : 0;
    wchar_t *v = n ? malloc((size_t)n * sizeof(*v)) : NULL;
    if (v) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, v, n);
    return v;
}
static char *utf8(const wchar_t *s) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, -1, NULL, 0, NULL, NULL);
    char *v = n ? malloc(n) : NULL;
    if (v) WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, -1, v, n, NULL, NULL);
    return v;
}
#endif
static int executable_file(const char *path) {
    int64_t size;
    if (!path || file_size(path, &size, NULL)) return 0;
#ifdef _WIN32
    return 1;
#else
    return access(path, X_OK) == 0;
#endif
}
static char *discover(browser_t b) {
#ifdef __APPLE__
    const char *suffix[] = {"Google Chrome.app/Contents/MacOS/Google Chrome", "Chromium.app/Contents/MacOS/Chromium",
        "Brave Browser.app/Contents/MacOS/Brave Browser", "Microsoft Edge.app/Contents/MacOS/Microsoft Edge"};
    char *user = getenv("HOME") ? file_join(getenv("HOME"), "Applications") : NULL;
    const char *roots[] = {user, "/Applications"};
    char *found = NULL;
    for (unsigned i = 0; i < 2 && !found; i++) {
        char *path = roots[i] ? file_join(roots[i], suffix[b]) : NULL;
        if (executable_file(path)) found = path; else free(path);
    }
    free(user);
    return found;
#elif defined(_WIN32)
    const wchar_t *products[] = {L"chrome.exe", L"chromium.exe", L"brave.exe", L"msedge.exe"};
    wchar_t key[256], value[32768];
    swprintf(key, 256, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%ls", products[b]);
    const HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (unsigned i = 0; i < 2; i++) {
        DWORD size = sizeof(value);
        if (RegGetValueW(roots[i], key, NULL, RRF_RT_REG_SZ, NULL, value, &size) == ERROR_SUCCESS) {
            char *path = utf8(value);
            if (executable_file(path)) return path;
            free(path);
        }
    }
    const wchar_t *variables[] = {L"LOCALAPPDATA", L"ProgramFiles", L"ProgramFiles(x86)"};
    const char *suffix[] = {"Google/Chrome/Application/chrome.exe", "Chromium/Application/chromium.exe",
        "BraveSoftware/Brave-Browser/Application/brave.exe", "Microsoft/Edge/Application/msedge.exe"};
    for (unsigned i = 0; i < 3; i++) {
        DWORD n = GetEnvironmentVariableW(variables[i], value, 32768);
        char *root = n && n < 32768 ? utf8(value) : NULL;
        char *path = root ? file_join(root, suffix[b]) : NULL;
        free(root);
        if (executable_file(path)) return path;
        free(path);
    }
    return NULL;
#else
    const char *tools[][3] = {{"google-chrome", "google-chrome-stable", NULL}, {"chromium", "chromium-browser", NULL},
        {"brave-browser", "brave-browser-stable", NULL}, {"microsoft-edge", "microsoft-edge-stable", NULL}};
    char *paths = file_string_copy(getenv("PATH") ? getenv("PATH") : "/usr/bin:/usr/local/bin");
    char *save = NULL, *found = NULL;
    for (char *root = paths ? strtok_r(paths, ":", &save) : NULL; root && !found; root = strtok_r(NULL, ":", &save)) {
        if (!file_is_absolute(root)) continue;
        for (unsigned i = 0; tools[b][i] && !found; i++) {
            char *path = file_join(root, tools[b][i]);
            if (executable_file(path)) found = path; else free(path);
        }
    }
    free(paths);
    return found;
#endif
}
static cJSON *read_json(const char *path, downloader_error_t *e) {
    unsigned char *bytes = NULL;
    size_t size = 0;
    file_error_t f = {0};
    if (!path || file_read_all(path, &bytes, &size, &f)) {
        fail(e, f.message);
        return NULL;
    }
    cJSON *j = size <= 65536 ? bj_parse((char *)bytes, size) : NULL;
    free(bytes);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        fail(e, "Malformed browser setup configuration. The existing file was preserved.");
        return NULL;
    }
    return j;
}
static int valid_id(const char *id) {
    return id && strlen(id) == 32 && strspn(id, "abcdefghijklmnop") == 32;
}
static int extension_id(const char *directory, char id[33], downloader_error_t *e) {
    char *path = file_join(directory, "manifest.json");
    cJSON *j = read_json(path, e);
    free(path);
    const char *key = bj_string(j, "key");
    unsigned char der[4096], digest[EVP_MAX_MD_SIZE];
    size_t length = key ? strlen(key) : 0;
    int size = length && length <= 4096 && length % 4 == 0 ? EVP_DecodeBlock(der, (const unsigned char *)key, (int)length) : -1;
    if (size > 0 && key[length - 1] == '=') size--;
    if (size > 0 && key[length - 2] == '=') size--;
    unsigned n = 0;
    int rc = size > 0 && EVP_Digest(der, (size_t)size, digest, &n, EVP_sha256(), NULL) && n == 32 ? 0 : -1;
    if (!rc) {
        for (unsigned i = 0; i < 16; i++) {
            id[i * 2] = (char)('a' + (digest[i] >> 4));
            id[i * 2 + 1] = (char)('a' + (digest[i] & 15));
        }
        id[32] = 0;
    }
    cJSON_Delete(j);
    return rc ? fail(e, "Bundled extension has no valid fixed public key. Reinstall Blitz's browser assets.") : 0;
}
void browser_setup_clear(browser_setup_t *s) {
    if (!s) return;
    free(s->executable); free(s->host); free(s->extension_directory); free(s->bridge_directory);
    free(s->data_directory); free(s->downloads_directory); free(s->previous_directory);
    for (unsigned i = 0; i < BROWSER_COUNT; i++) free(s->browsers[i]);
    memset(s, 0, sizeof(*s));
}
int browser_setup_open(const downloader_config_t *cfg, const char *exe, const char *bridge_directory, browser_setup_t *s, downloader_error_t *e) {
    browser_setup_t copy = {0};
    char *unused = NULL;
    file_error_t f = {0};
    copy.executable = exe ? file_absolute(exe) : ipc_executable();
    char *parent = copy.executable ? file_parent(copy.executable) : NULL;
#ifdef _WIN32
    copy.host = parent ? file_join(parent, "blitz-native-host.exe") : NULL;
#else
    copy.host = parent ? file_join(parent, "blitz-native-host") : NULL;
#endif
    copy.extension_directory = parent ? file_join(parent, "browser-extension") : NULL;
    char *manifest = copy.extension_directory ? file_join(copy.extension_directory, "manifest.json") : NULL;
    if (!manifest || file_exists(manifest, NULL) != 1) {
        free(copy.extension_directory);
        copy.extension_directory = parent ? file_join(parent, "../share/blitz/browser-extension") : NULL;
    }
    free(manifest); free(parent);
    int rc = !executable_file(copy.executable) || !executable_file(copy.host) ?
        fail(e, "Blitz and blitz-native-host must be installed together. Rebuild or reinstall Blitz.") : 0;
    if (!rc && bridge_directory) {
        copy.bridge_directory = file_absolute(bridge_directory);
        if (!copy.bridge_directory) rc = fail(e, "Unable to resolve bridge configuration directory.");
    } else if (!rc && file_default_directories(&copy.bridge_directory, &unused, &f)) rc = fail(e, f.message);
    free(unused);
    if (!rc) copy.data_directory = ipc_data_directory(cfg, e);
    if (!rc && !copy.data_directory) rc = -1;
    if (!rc && cfg && cfg->downloads_directory) {
        copy.downloads_directory = file_absolute(cfg->downloads_directory);
        if (!copy.downloads_directory) rc = fail(e, "Unable to resolve download directory override.");
    }
    if (!rc) rc = extension_id(copy.extension_directory, copy.extension_id, e);
    char *path = copy.bridge_directory ? file_join(copy.bridge_directory, "browser-bridge.json") : NULL;
    if (!rc && path && file_exists(path, NULL) == 1) {
        cJSON *j = read_json(path, e);
        const char *previous = bj_string(j, "data_directory");
        if (!j || !previous || !file_is_absolute(previous)) rc = fail(e, "Existing bridge configuration is invalid. It was preserved.");
        else {
            copy.previous_directory = file_string_copy(previous);
            if (!copy.previous_directory) rc = fail(e, "Unable to copy bridge queue path.");
            else copy.conflicting_queue = !ipc_same_directory(previous, copy.data_directory);
        }
        cJSON_Delete(j);
    }
    free(path);
    if (!rc) for (unsigned i = 0; i < BROWSER_COUNT; i++) copy.browsers[i] = discover((browser_t)i);
    if (rc) { browser_setup_clear(&copy); return -1; }
    *s = copy;
    return 0;
}
int browser_setup_open_client(blitz_client_t *client, browser_setup_t *s, downloader_error_t *e) {
    settings_t settings = {0};
    char *override = NULL;
    if (client_get_settings(client, &settings, &override, e)) return -1;
    downloader_config_t cfg = {0};
    cfg.data_directory = client_data_directory(client);
    cfg.downloads_directory = override && *override ? override : NULL;
    int rc = browser_setup_open(&cfg, NULL, NULL, s, e);
    settings_clear(&settings); free(override);
    return rc;
}
static char *manifest_path(const browser_setup_t *s, browser_t b) {
#ifdef _WIN32
    const char *files[] = {HOST_NAME ".chrome.json", HOST_NAME ".chromium.json", HOST_NAME ".brave.json", HOST_NAME ".edge.json"};
    return file_join(s->bridge_directory, files[b]);
#else
    (void)s;
#ifdef __APPLE__
    const char *suffix[] = {"Google/Chrome", "Chromium", "BraveSoftware/Brave-Browser", "Microsoft Edge"};
    char *base = getenv("HOME") ? file_join(getenv("HOME"), "Library/Application Support") : NULL;
#else
    const char *suffix[] = {"google-chrome", "chromium", "BraveSoftware/Brave-Browser", "microsoft-edge"};
    char *base = getenv("XDG_CONFIG_HOME") && *getenv("XDG_CONFIG_HOME") ? file_string_copy(getenv("XDG_CONFIG_HOME")) :
        getenv("HOME") ? file_join(getenv("HOME"), ".config") : NULL;
#endif
    char *root = base ? file_join(base, suffix[b]) : NULL;
    char *path = root ? file_join(root, "NativeMessagingHosts/" HOST_NAME ".json") : NULL;
    free(base); free(root);
    return path;
#endif
}
static int write_json(const char *path, const cJSON *j, downloader_error_t *e) {
    char *text = cJSON_Print(j), *parent = path ? file_parent(path) : NULL;
    file_error_t f = {0};
    int rc = !text || !parent ? fail(e, "Unable to allocate browser registration.") : 0;
    if (!rc && (file_make_dirs(parent, &f) || file_write_atomic(path, text, strlen(text), &f))) rc = fail(e, f.message);
#ifndef _WIN32
    if (!rc && chmod(path, 0600)) rc = fail(e, "Unable to protect browser registration permissions.");
#endif
    free(text); free(parent);
    return rc;
}
static int register_key(browser_t b, const char *path, const browser_services_t *services, downloader_error_t *e) {
    const char *products[] = {"Google\\Chrome", "Chromium", "BraveSoftware\\Brave-Browser", "Microsoft\\Edge"};
    char key[256];
    snprintf(key, sizeof(key), "Software\\%s\\NativeMessagingHosts\\" HOST_NAME, products[b]);
    if (services && services->registry) return services->registry(services->argument, key, path, e);
#ifdef _WIN32
    wchar_t *wkey = wide(key), *wpath = wide(path);
    HKEY handle = NULL;
    LSTATUS code = wkey && wpath ? RegCreateKeyExW(HKEY_CURRENT_USER, wkey, 0, NULL, 0, KEY_SET_VALUE, NULL, &handle, NULL) : ERROR_NOT_ENOUGH_MEMORY;
    if (code == ERROR_SUCCESS) code = RegSetValueExW(handle, NULL, 0, REG_SZ, (const BYTE *)wpath, (DWORD)((wcslen(wpath) + 1) * sizeof(*wpath)));
    if (handle) RegCloseKey(handle);
    free(wkey); free(wpath);
    return code == ERROR_SUCCESS ? 0 : fail(e, "Unable to register the native host for this Windows user. Retry browser setup.");
#else
    (void)e;
    return 0;
#endif
}
int browser_setup_register(browser_setup_t *s, browser_t b, int switch_queue, const browser_services_t *services, downloader_error_t *e) {
    if (b < 0 || b >= BROWSER_COUNT || !s->browsers[b]) return fail(e, "Select an installed browser.");
    if (!executable_file(s->host) || !executable_file(s->executable)) return fail(e, "Blitz or its native host is missing. Reinstall before registering.");
    file_error_t f = {0};
    if (file_make_dirs(s->bridge_directory, &f)) return fail(e, f.message);
    char *lockpath = file_join(s->bridge_directory, "browser-setup.lock");
    file_lock_t *lock = NULL;
    int rc = !lockpath || file_lock_open(lockpath, &lock, &f) ? fail(e, "Browser setup is already running. Try again shortly.") : 0;
    free(lockpath);
    char *config_path = file_join(s->bridge_directory, "browser-bridge.json");
    char *path = manifest_path(s, b);
    cJSON *config = NULL, *manifest = NULL;
    if (!rc && (!config_path || !path)) rc = fail(e, "Unable to resolve browser registration paths.");
    int exists = config_path ? file_exists(config_path, NULL) : -1;
    if (!rc) {
        config = exists == 1 ? read_json(config_path, e) : exists == 0 ? cJSON_CreateObject() : NULL;
        if (!config) rc = fail(e, "Unable to read bridge configuration. The existing file was preserved.");
    }
    const char *previous = bj_string(config, "data_directory");
    if (!rc && exists == 1) {
        const cJSON *version = cJSON_GetObjectItemCaseSensitive(config, "version");
        if (!previous || !file_is_absolute(previous) || !cJSON_IsNumber(version) || version->valuedouble != BRIDGE_VERSION)
            rc = fail(e, "Existing bridge configuration is invalid. It was preserved.");
        else if (!ipc_same_directory(previous, s->data_directory) && !switch_queue)
            rc = fail(e, "Browser downloads use another queue. Select Use this queue to switch explicitly.");
    }
    cJSON *origins = cJSON_GetObjectItemCaseSensitive(config, "allowed_origins");
    if (!rc && origins && !cJSON_IsArray(origins)) rc = fail(e, "Invalid extension origins in the existing bridge configuration.");
    if (!rc && !origins) { origins = cJSON_CreateArray(); cJSON_AddItemToObject(config, "allowed_origins", origins); }
    const char *id = browser_store_url(b) ? (b == BROWSER_EDGE ? BLITZ_EDGE_EXTENSION_ID : BLITZ_CHROME_EXTENSION_ID) : s->extension_id;
    char origin[64]; snprintf(origin, sizeof(origin), "chrome-extension://%s/", id);
    int present = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, origins) {
        const char *value = cJSON_IsString(item) ? item->valuestring : NULL;
        char saved_id[33] = {0};
        if (value && strlen(value) == 52) memcpy(saved_id, value + 19, 32);
        if (!value || strlen(value) != 52 || strncmp(value, "chrome-extension://", 19) || value[51] != '/' || !valid_id(saved_id))
            rc = fail(e, "Invalid extension origin in the existing bridge configuration. It was preserved.");
        if (value && !strcmp(value, origin)) present = 1;
    }
    if (!rc && !valid_id(id)) rc = fail(e, "Invalid configured extension ID.");
    if (!rc && !present) cJSON_AddItemToArray(origins, cJSON_CreateString(origin));
    if (!rc && file_exists(path, NULL) == 1) {
        cJSON *old = read_json(path, e);
        const char *name = bj_string(old, "name");
        if (!name || strcmp(name, HOST_NAME)) rc = fail(e, "Unrecognized native-host manifest. It was preserved.");
        cJSON_Delete(old);
    }
    if (!rc) {
        // Replace fields explicitly while preserving earlier authorized origins.
        const char *fields[] = {"version", "blitz_executable", "data_directory", "downloads_directory"};
        for (unsigned i = 0; i < 4; i++) cJSON_DeleteItemFromObjectCaseSensitive(config, fields[i]);
        cJSON_AddNumberToObject(config, "version", BRIDGE_VERSION);
        cJSON_AddStringToObject(config, "blitz_executable", s->executable);
        cJSON_AddStringToObject(config, "data_directory", s->data_directory);
        if (s->downloads_directory) cJSON_AddStringToObject(config, "downloads_directory", s->downloads_directory);
        manifest = cJSON_CreateObject();
        cJSON_AddStringToObject(manifest, "name", HOST_NAME);
        cJSON_AddStringToObject(manifest, "description", "Blitz browser download bridge");
        cJSON_AddStringToObject(manifest, "path", s->host);
        cJSON_AddStringToObject(manifest, "type", "stdio");
        cJSON_AddItemToObject(manifest, "allowed_origins", cJSON_Duplicate(origins, 1));
        rc = write_json(config_path, config, e);
        if (!rc) rc = write_json(path, manifest, e);
        if (!rc) rc = register_key(b, path, services, e);
        if (!rc) s->conflicting_queue = 0;
    }
    cJSON_Delete(config); cJSON_Delete(manifest);
    free(config_path); free(path); file_lock_close(lock);
    return rc;
}
#ifndef _WIN32
static void *reap_browser(void *argument) {
    pid_t child = *(pid_t *)argument;
    free(argument);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}
#endif
static int launch(const char *exe, const char *const *args, const browser_services_t *services, downloader_error_t *e) {
    if (services && services->launch) return services->launch(services->argument, exe, args, e);
#ifdef _WIN32
    // Only fixed browser flags and validated store/internal URLs reach this path.
    wchar_t *tool = wide(exe), *parameter = wide(args[1]);
    wchar_t *url = args[2] ? wide(args[2]) : NULL;
    size_t length = parameter ? wcslen(parameter) + (url ? wcslen(url) : 0) + 8 : 0;
    wchar_t *parameters = length ? malloc(length * sizeof(*parameters)) : NULL;
    if (parameters) swprintf(parameters, length, L"\"%ls\" %ls", parameter, url ? url : L"");
    SHELLEXECUTEINFOW request = {0};
    request.cbSize = sizeof(request); request.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    request.lpFile = tool; request.lpParameters = parameters; request.nShow = SW_SHOWNORMAL;
    HRESULT initialized = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int ok = SUCCEEDED(initialized) && tool && parameters && ShellExecuteExW(&request);
    if (SUCCEEDED(initialized)) CoUninitialize();
    free(tool); free(parameter); free(url); free(parameters);
    return ok ? 0 : fail(e, "Bridge configured, but Windows could not open the browser or extension folder. Retry Open browser.");
#else
    posix_spawn_file_actions_t files;
    int code = posix_spawn_file_actions_init(&files);
    if (code) return fail(e, "Unable to prepare browser launch.");
    code = posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    if (!code) code = posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
    if (!code) code = posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
    pid_t *child = malloc(sizeof(*child));
    if (!child) code = ENOMEM;
    if (!code) code = posix_spawnp(child, exe, &files, NULL, (char *const *)args, environ);
    posix_spawn_file_actions_destroy(&files);
    if (code) { free(child); return fail(e, "Bridge configured, but the browser or extension folder could not open. Retry Open browser."); }
    pthread_t reaper;
    if (pthread_create(&reaper, NULL, reap_browser, child) == 0) pthread_detach(reaper);
    else { free(child); return fail(e, "Browser launched, but its launcher could not be monitored."); }
    return 0;
#endif
}
int browser_setup_launch(const browser_setup_t *s, browser_t b, const browser_services_t *services, downloader_error_t *e) {
    if (b < 0 || b >= BROWSER_COUNT || !s->browsers[b]) return fail(e, "Select an installed browser.");
    const char *url = browser_store_url(b);
    const char *args[] = {s->browsers[b], "--new-tab", url ? url : pages[b], NULL};
    int rc = launch(args[0], args, services, e);
    if (rc || url) return rc;
#ifdef __APPLE__
    const char *folder[] = {"/usr/bin/open", s->extension_directory, NULL};
#elif defined(_WIN32)
    const char *folder[] = {"explorer.exe", s->extension_directory, NULL};
#else
    const char *folder[] = {"xdg-open", s->extension_directory, NULL};
#endif
    return launch(folder[0], folder, services, e);
}
