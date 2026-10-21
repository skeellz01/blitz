#include "console_services.h"
#include "file.h"
#include <inttypes.h>
#include <stdlib.h>

static const char *test_directory;

static int fake_execute(void *argument, action_t action, const char *path, actions_error_t *error) {
    (void) argument;
    char *log = file_join(test_directory, "actions.log");
    FILE *output = log != NULL ? file_open(log, "ab", NULL) : NULL;
    free(log);
    if (output == NULL) {
        if (error != NULL) snprintf(error->message, sizeof(error->message), "Unable to write fake action log.");
        return -1;
    }
    fprintf(output, "%d %s\n", (int) action, path != NULL ? path : "power");
    return fclose(output) == 0 ? 0 : -1;
}

// The test driver updates a file-backed clock while the console waits for
// input, proving that idle callbacks service countdowns without another keystroke.
static uint64_t fake_clock(void *argument) {
    (void) argument;
    char *path = file_join(test_directory, "test-clock");
    unsigned char *text = NULL;
    size_t size;
    uint64_t value = 1000;
    if (path != NULL && file_read_all(path, &text, &size, NULL) == 0) {
        value = strtoull((char *) text, NULL, 10);
        free(text);
    }
    free(path);
    return value;
}

downloader_services_t console_test_services(const char *data_directory) {
    test_directory = data_directory;
    downloader_services_t services = {{fake_execute, NULL}, fake_clock, NULL};
    return services;
}
