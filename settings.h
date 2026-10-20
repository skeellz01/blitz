//
// Persistent preferences. A saved on-complete action still needs enabling for each run.
//
#ifndef BLITZ_SETTINGS_H
#define BLITZ_SETTINGS_H

#include <stddef.h>

typedef enum {
    SETTINGS_ACTION_NONE, SETTINGS_ACTION_OPEN_FILE,
    SETTINGS_ACTION_SHUTDOWN, SETTINGS_ACTION_RESTART
} completion_action_t;

typedef struct {
    char *download_directory;
    completion_action_t completion_action;
} settings_t;
typedef struct { char message[256]; } settings_error_t;

// Outputs own their strings. Start with {0}, clear before reusing them.
int settings_defaults(settings_t *settings, settings_error_t *error);
int settings_copy(settings_t *output, const settings_t *settings, settings_error_t *error);
void settings_clear(settings_t *settings);
// Missing files use defaults. Malformed files are never replaced by load.
int settings_load(const char *path, settings_t *settings, settings_error_t *error);
// Validation creates the absolute directory and checks it with an exclusive write.
int settings_validate(const settings_t *settings, settings_error_t *error);
int settings_save(const char *path, const settings_t *settings, settings_error_t *error);
const char* settings_action_name(completion_action_t action);

#endif //BLITZ_SETTINGS_H
