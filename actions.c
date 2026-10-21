// This module reports whether the OS launcher accepted an action. Queue policy,
// countdowns, and the final cancellation boundary belong to the downloader scheduler.
#ifndef _WIN32
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "actions.h"
#include "file.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#else
#include <pthread.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
#endif

struct actions_request {
    int finished;
    int failed;
    char error[256];
#ifndef _WIN32
    pid_t process;
#endif
};

static int fail(actions_error_t *error, const char *message) {
    if (error != NULL) snprintf(error->message, sizeof(error->message), "%s", message);
    return -1;
}

// Use elapsed time for deadlines; changing the system date must not advance
// or extend a completion-action countdown.
uint64_t actions_monotonic_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) abort();
    return (uint64_t) time.tv_sec * 1000 + (uint64_t) time.tv_nsec / 1000000;
#endif
}

#ifdef _WIN32
static int windows_request(action_t action, const char *path, actions_error_t *error) {
    if (action == ACTION_OPEN_FILE) {
        int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
        wchar_t *wide = count > 0 ? malloc((size_t) count * sizeof(wchar_t)) : NULL;
        if (wide == NULL) return fail(error, "Unable to convert the file path to Windows Unicode.");
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count);
        HRESULT initialized = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (FAILED(initialized)) { free(wide); return fail(error, "Unable to initialize COM for opening the file."); }
        SHELLEXECUTEINFOW request = {0};
        request.cbSize = sizeof(request);
        request.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        request.lpVerb = L"open";
        request.lpFile = wide;
        request.nShow = SW_SHOWNORMAL;
        int accepted = ShellExecuteExW(&request) != 0;
        DWORD code = accepted ? 0 : GetLastError();
        CoUninitialize();
        free(wide);
        if (accepted) return 0;
        if (error != NULL) snprintf(error->message, sizeof(error->message), "Windows could not open the file (error %lu).", (unsigned long) code);
        return -1;
    }
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return fail(error, "Windows did not grant access to the shutdown privilege.");
    TOKEN_PRIVILEGES privilege = {0}, previous = {0};
    DWORD previous_size = sizeof(previous);
    privilege.PrivilegeCount = 1;
    int accepted = LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &privilege.Privileges[0].Luid) != 0;
    privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (accepted) {
        SetLastError(ERROR_SUCCESS);
        accepted = AdjustTokenPrivileges(token, FALSE, &privilege, sizeof(previous), &previous, &previous_size) && GetLastError() == ERROR_SUCCESS;
    }
    if (!accepted) { CloseHandle(token); return fail(error, "The shutdown privilege is unavailable for this user."); }
    // Never force applications to close; Windows may reject or defer the request.
    accepted = ExitWindowsEx(action == ACTION_SHUTDOWN ? EWX_POWEROFF : EWX_REBOOT,
                            SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_FLAG_PLANNED) != 0;
    DWORD code = accepted ? 0 : GetLastError();
    AdjustTokenPrivileges(token, FALSE, &previous, 0, NULL, NULL);
    CloseHandle(token);
    if (accepted) return 0;
    if (error != NULL) snprintf(error->message, sizeof(error->message), "Windows rejected the power request (error %lu).", (unsigned long) code);
    return -1;
}
#else
// Reaping is separate from closing Blitz: some xdg-open launchers stay alive
// until the associated application exits. No context or settings are borrowed.
static void* reap_launcher(void *argument) {
    pid_t process = *(pid_t *) argument;
    free(argument);
    while (waitpid(process, NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}
#endif

actions_request_t* actions_start(action_t action, const char *path,
                                  const actions_executor_t *executor, actions_error_t *error) {
    if (action < ACTION_OPEN_FILE || action > ACTION_RESTART ||
        (action == ACTION_OPEN_FILE && !file_is_absolute(path)) ||
        (executor != NULL && executor->execute == NULL)) {
        fail(error, "Invalid on-complete action or file path.");
        return NULL;
    }
    actions_request_t *request = calloc(1, sizeof(*request));
    if (request == NULL) { fail(error, "Unable to allocate action request."); return NULL; }
    if (executor != NULL) {
        if (executor->execute(executor->argument, action, path, error) != 0) { free(request); return NULL; }
        request->finished = 1;
        return request;
    }
#ifdef _WIN32
    if (windows_request(action, path, error) != 0) { free(request); return NULL; }
    request->finished = 1;
#else
    // Arguments are passed directly to the executable, never through a shell.
#ifdef __APPLE__
    const char *tool = action == ACTION_OPEN_FILE ? "/usr/bin/open" : "/usr/bin/osascript";
    const char *script = action == ACTION_SHUTDOWN ? "tell application \"System Events\" to shut down" :
                                                    "tell application \"System Events\" to restart";
    char *open_arguments[] = {(char *) tool, (char *) path, NULL};
    char *power_arguments[] = {(char *) tool, "-e", (char *) script, NULL};
#else
    const char *tool = action == ACTION_OPEN_FILE ? "xdg-open" : "systemctl";
    char *open_arguments[] = {(char *) tool, (char *) path, NULL};
    char *power_arguments[] = {(char *) tool, "--no-ask-password",
                              action == ACTION_SHUTDOWN ? "poweroff" : "reboot", NULL};
#endif
    // Keep subprocess diagnostics out of the menu; exit status is reported as an
    // action notification. OS authorization dialogs still belong to the OS.
    posix_spawn_file_actions_t files;
    int code = posix_spawn_file_actions_init(&files);
    if (code == 0) {
        code = posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        if (code == 0) code = posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        if (code == 0) code = posix_spawn_file_actions_addopen(&files, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (code == 0) {
            posix_spawnattr_t attributes;
            code = posix_spawnattr_init(&attributes);
            if (code == 0) {
#ifdef __APPLE__
                // Only the explicit stdin/stdout/stderr actions survive exec.
                code = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
                if (code == 0) code = posix_spawnp(&request->process, tool, &files, &attributes,
                                  action == ACTION_OPEN_FILE ? open_arguments : power_arguments, environ);
                posix_spawnattr_destroy(&attributes);
            }
        }
        posix_spawn_file_actions_destroy(&files);
    }
    if (code != 0) {
        if (error != NULL) snprintf(error->message, sizeof(error->message), "Unable to launch %s: %s", tool, strerror(code));
        free(request);
        return NULL;
    }
#endif
    return request;
}

// Poll launcher acceptance without blocking the scheduler. Success here does
// not mean that an opened application exited or a power transition has finished.
int actions_poll(actions_request_t *request, actions_error_t *error) {
    if (request == NULL) return fail(error, "An action request is required.");
#ifndef _WIN32
    if (!request->finished) {
        int status = 0;
        pid_t result = waitpid(request->process, &status, WNOHANG);
        if (result == 0 || (result < 0 && errno == EINTR)) return 0;
        request->finished = 1;
        request->failed = result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
        if (request->failed) snprintf(request->error, sizeof(request->error),
            "Action launcher failed (exit status %d). Check the file association, tool installation, or OS authorization.",
            result > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
#endif
    return request->failed ? fail(error, request->error) : 1;
}

void actions_release(actions_request_t *request) {
    if (request == NULL) return;
#ifndef _WIN32
    if (!request->finished) {
        pid_t *process = malloc(sizeof(*process));
        if (process != NULL) {
            *process = request->process;
            pthread_t reaper;
            if (pthread_create(&reaper, NULL, reap_launcher, process) == 0) pthread_detach(reaper);
            else free(process);
        }
    }
#endif
    free(request);
}
