// Browser writes stay in an isolated home. Fake launch/registry callbacks prove
// setup never needs to open a browser or modify the developer's registry.
#include "browser.h"
#include "bridge_json.h"
#include "file.h"
#include "ipc.h"
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #x, error.message); abort(); } } while (0)

typedef struct { browser_setup_t *setup; browser_t browser; int launches, registrations, fail_launch, fail_registry; } fake_t;
static cJSON *json_file(const char *path) {
    unsigned char *bytes = NULL; size_t size = 0;
    if (file_read_all(path, &bytes, &size, NULL)) return NULL;
    cJSON *j = bj_parse((char *)bytes, size);
    free(bytes);
    return j;
}
static int fake_registry(void *arg, const char *key, const char *path, downloader_error_t *e) {
    fake_t *fake = arg;
    downloader_error_t error = {0};
    CHECK(strstr(key, "NativeMessagingHosts\\com.blitz.downloads"));
    cJSON *j = json_file(path);
    CHECK(j && !strcmp(bj_string(j, "path"), fake->setup->host));
    CHECK(!strcmp(bj_string(j, "name"), "com.blitz.downloads"));
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(j, "allowed_origins")) >= 1);
    cJSON_Delete(j);
    fake->registrations++;
    if (fake->fail_registry) { snprintf(e->message, sizeof(e->message), "Fake registry failure."); return -1; }
    return 0;
}
static int fake_launch(void *arg, const char *exe, const char *const *args, downloader_error_t *e) {
    fake_t *fake = arg;
    downloader_error_t error = {0};
    CHECK(!strcmp(exe, args[0]));
    if (!(fake->launches % 2) || browser_store_url(fake->browser)) {
        CHECK(!strcmp(exe, fake->setup->browsers[fake->browser]));
        CHECK(!strcmp(args[1], "--new-tab"));
        CHECK(!strcmp(args[2], browser_store_url(fake->browser) ? browser_store_url(fake->browser) : browser_extensions_page(fake->browser)));
        CHECK(!args[3]);
    } else { CHECK(!strcmp(args[1], fake->setup->extension_directory)); CHECK(!args[2]); }
    fake->launches++;
    if (fake->fail_launch) { snprintf(e->message, sizeof(e->message), "Fake browser launch failure."); return -1; }
    return 0;
}
static void environment(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
static int run(int argc, char **argv) {
    downloader_error_t error = {0};
    CHECK(argc == 3);
    char *root = file_absolute(argv[1]);
    if (root && file_exists(root, NULL) == 1) CHECK(!file_remove_tree(root, NULL));
    CHECK(root && !file_make_dirs(root, NULL));
    char *config_root = file_join(root, "config"), *data_root = file_join(root, "data");
    char *bridge_root = file_join(root, "bridge");
    environment("HOME", root); environment("LOCALAPPDATA", root);
    environment("XDG_CONFIG_HOME", config_root); environment("XDG_DATA_HOME", data_root);
    downloader_config_t cfg = {0};
    char *queue = file_join(root, "queue-文件"), *downloads = file_join(root, "downloads with spaces");
    cfg.data_directory = queue;
    cfg.downloads_directory = downloads;
    browser_setup_t setup = {0};
    CHECK(!browser_setup_open(&cfg, argv[2], bridge_root, &setup, &error));
    CHECK(strlen(setup.extension_id) == 32 && strspn(setup.extension_id, "abcdefghijklmnop") == 32);
    char saved_id[33]; strcpy(saved_id, setup.extension_id);
    fake_t fake = {.setup=&setup};
    browser_services_t services = {fake_launch, fake_registry, &fake};
    for (unsigned i = 0; i < BROWSER_COUNT; i++) {
        free(setup.browsers[i]); setup.browsers[i] = file_string_copy(argv[2]);
        fake.browser = (browser_t)i; fake.launches = 0;
        CHECK(!browser_setup_register(&setup, (browser_t)i, 0, &services, &error));
        CHECK(!browser_setup_register(&setup, (browser_t)i, 0, &services, &error));
        CHECK(!browser_setup_launch(&setup, (browser_t)i, &services, &error));
        CHECK(fake.launches == (browser_store_url((browser_t)i) ? 1 : 2));
    }
    CHECK(fake.registrations == 8);
    fake.launches = 0; fake.fail_launch = 1;
    CHECK(browser_setup_launch(&setup, BROWSER_EDGE, &services, &error) == -1);
    fake.fail_launch = 0; fake.fail_registry = 1;
    CHECK(browser_setup_register(&setup, BROWSER_EDGE, 0, &services, &error) == -1);
    fake.fail_registry = 0;
    char *path = file_join(setup.bridge_directory, "browser-bridge.json");
    cJSON *j = json_file(path);
    CHECK(!strcmp(bj_string(j, "downloads_directory"), setup.downloads_directory));
    cJSON_Delete(j);
    browser_setup_clear(&setup);
    char *other = file_join(root, "other-queue"); cfg.data_directory = other;
    cfg.downloads_directory = NULL;
    CHECK(!browser_setup_open(&cfg, argv[2], bridge_root, &setup, &error));
    CHECK(!strcmp(setup.extension_id, saved_id) && setup.conflicting_queue);
    free(setup.browsers[BROWSER_CHROME]); setup.browsers[BROWSER_CHROME] = file_string_copy(argv[2]);
    CHECK(browser_setup_register(&setup, BROWSER_CHROME, 0, &services, &error) == -1);
    CHECK(!browser_setup_register(&setup, BROWSER_CHROME, 1, &services, &error));
    j = json_file(path);
    CHECK(!strcmp(bj_string(j, "data_directory"), setup.data_directory));
    CHECK(!cJSON_GetObjectItemCaseSensitive(j, "downloads_directory"));
    // Existing explicit origins survive a new registration; wildcard origins
    // are rejected without changing the saved configuration.
    cJSON *origins = cJSON_GetObjectItemCaseSensitive(j, "allowed_origins");
    cJSON_AddItemToArray(origins, cJSON_CreateString("chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/"));
    char *text = cJSON_PrintUnformatted(j);
    CHECK(!file_write_atomic(path, text, strlen(text), NULL)); free(text); cJSON_Delete(j);
    CHECK(!browser_setup_register(&setup, BROWSER_CHROME, 0, &services, &error));
    j = json_file(path); origins = cJSON_GetObjectItemCaseSensitive(j, "allowed_origins");
    CHECK(cJSON_GetArraySize(origins) >= 2);
    cJSON_AddItemToArray(origins, cJSON_CreateString("chrome-extension://*/"));
    text = cJSON_PrintUnformatted(j);
    CHECK(!file_write_atomic(path, text, strlen(text), NULL));
    CHECK(browser_setup_register(&setup, BROWSER_CHROME, 0, &services, &error) == -1);
    unsigned char *after = NULL; size_t size = 0;
    CHECK(!file_read_all(path, &after, &size, NULL) && size == strlen(text) && !memcmp(after, text, size));
    free(after); free(text); cJSON_Delete(j);
    CHECK(browser_setup_register(&setup, BROWSER_COUNT, 0, &services, &error) == -1);
    free(setup.browsers[BROWSER_CHROME]); setup.browsers[BROWSER_CHROME] = NULL;
    CHECK(browser_setup_register(&setup, BROWSER_CHROME, 0, &services, &error) == -1);
    browser_setup_clear(&setup);
    CHECK(browser_setup_open(&cfg, "/missing/blitz", bridge_root, &setup, &error) == -1);
    free(path); free(other); free(queue); free(downloads);
    free(config_root); free(data_root); free(bridge_root); free(root);
    puts("Isolated browser registration, stable identity, queue switching, and fake launches passed.");
    return 0;
}
int main(int argc, char **argv) { return ipc_main(run, argc, argv); }
