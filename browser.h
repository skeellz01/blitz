// Browser setup belongs to the terminal client, not the background downloader.
// Returned setup paths are owned; registration never grants wildcard origins.
#ifndef BLITZ_BROWSER_H
#define BLITZ_BROWSER_H
#include "downloader.h"
#include "client.h"

typedef enum { BROWSER_CHROME, BROWSER_CHROMIUM, BROWSER_BRAVE, BROWSER_EDGE, BROWSER_COUNT } browser_t;
typedef struct {
    char *executable, *host, *extension_directory, *bridge_directory;
    char *data_directory, *downloads_directory, *previous_directory;
    char *browsers[BROWSER_COUNT];
    char extension_id[33];
    int conflicting_queue;
} browser_setup_t;
typedef struct {
    int (*launch)(void *, const char *, const char *const *, downloader_error_t *);
    int (*registry)(void *, const char *, const char *, downloader_error_t *);
    void *argument;
} browser_services_t;

const char *browser_name(browser_t browser);
const char *browser_extensions_page(browser_t browser);
const char *browser_store_url(browser_t browser);
// A NULL bridge directory uses the platform default. Tests supply an isolated
// directory rather than relying on environment overrides of Windows Known Folders.
int browser_setup_open(const downloader_config_t *config, const char *executable, const char *bridge_directory,
                        browser_setup_t *setup, downloader_error_t *error);
int browser_setup_open_client(blitz_client_t *client, browser_setup_t *setup, downloader_error_t *error);
void browser_setup_clear(browser_setup_t *setup);
int browser_setup_register(browser_setup_t *setup, browser_t browser, int switch_queue,
                            const browser_services_t *services, downloader_error_t *error);
int browser_setup_launch(const browser_setup_t *setup, browser_t browser,
                          const browser_services_t *services, downloader_error_t *error);
#endif
