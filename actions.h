// Native requests own their launcher state, never the downloaded file.
#ifndef BLITZ_ACTIONS_H
#define BLITZ_ACTIONS_H

#include <stdint.h>

typedef enum { ACTION_OPEN_FILE = 1, ACTION_SHUTDOWN, ACTION_RESTART } action_t;
typedef struct { char message[256]; } actions_error_t;
typedef struct actions_request actions_request_t;
// Tests supply this executor; production passes NULL to use the native backend.
// It runs on an action worker. The path is absolute for OPEN_FILE, else NULL.
typedef struct {
    int (*execute)(void *argument, action_t action, const char *path, actions_error_t *error);
    void *argument;
} actions_executor_t;

// Call start outside the scheduler: OS launch/permission handling may take time.
actions_request_t* actions_start(action_t action, const char *path,
                                  const actions_executor_t *executor, actions_error_t *error);
// Nonblocking launcher monitoring: 0 pending, 1 accepted, -1 rejected.
int actions_poll(actions_request_t *request, actions_error_t *error);
// Does not wait for opened applications. A pending POSIX launcher is reaped later.
void actions_release(actions_request_t *request);
uint64_t actions_monotonic_ms(void);

#endif //BLITZ_ACTIONS_H
