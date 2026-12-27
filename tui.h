#ifndef BLITZ_TUI_H
#define BLITZ_TUI_H
#include "client.h"

// Runs on the client's opening thread. The caller retains ownership and must
// close the client. A remote client detaches without stopping the service.
#define TUI_UPDATE 1
// Returns TUI_UPDATE to review a release, 0 on user exit, -1 on runtime failure, or -2
// when initialization fails and the caller can safely fall back to the console.
// All return paths release UI resources and restore terminal state.
int tui_run(blitz_client_t *context, downloader_error_t *error);
#endif
