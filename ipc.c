// Native browser framing and private service IPC use different channels. This
// module owns the local endpoint, exact-byte I/O, and detached process lifecycle.
#include "ipc.h"
#include "file.h"
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#ifdef _WIN32
#include <sddl.h>
#include <wchar.h>
#include <shellapi.h>
#include <io.h>
#else
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

static int fail(downloader_error_t *e, const char *s) {
    if (e)
        snprintf(e->message, sizeof(e->message), "%s", s);
    return -1;
}
#ifdef _WIN32
static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *v = n ? malloc((size_t)n * sizeof(*v)) : NULL;
    if (v && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, v, n)) {
        free(v);
        return NULL;
    }
    return v;
}
static char *utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, NULL, 0, NULL, NULL);
    char *v = n ? malloc(n) : NULL;
    if (v && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, v, n, NULL, NULL)) {
        free(v);
        return NULL;
    }
    return v;
}
static wchar_t *user_sid(void) {
    HANDLE t = NULL;
    DWORD n = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t))
        return NULL;
    GetTokenInformation(t, TokenUser, NULL, 0, &n);
    TOKEN_USER *u = malloc(n);
    wchar_t *sid = NULL;
    if (u && GetTokenInformation(t, TokenUser, u, n, &n))
        ConvertSidToStringSidW(u->User.Sid, &sid);
    free(u);
    CloseHandle(t);
    return sid; // LocalFree.
}
#endif
// Resolve aliases before hashing service identity. Two paths to the same data
// directory must attach to one owner instead of competing for its history lock.
char *ipc_data_directory(const downloader_config_t *config, downloader_error_t *e) {
    char *data = NULL, *downloads = NULL;
    if (config && config->data_directory)
        data = file_absolute(config->data_directory);
    else {
        file_error_t f = {0};
        if (file_default_directories(&data, &downloads, &f)) {
            fail(e, f.message);
            return NULL;
        }
        free(downloads);
    }
    file_error_t f = {0};
    if (!data || file_make_dirs(data, &f)) {
        free(data);
        fail(e, "Unable to create service data directory.");
        return NULL;
    }
#ifdef _WIN32
    wchar_t *w = wide(data);
    HANDLE h = w ? CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL)
                 : INVALID_HANDLE_VALUE;
    wchar_t resolved[32768];
    char *canonical = NULL;
    if (h != INVALID_HANDLE_VALUE) {
        DWORD n = GetFinalPathNameByHandleW(h, resolved, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n && n < 32768) {
            CharLowerBuffW(resolved, n);
            canonical = utf8(resolved);
        }
        CloseHandle(h);
    }
    free(w);
#else
    char *canonical = realpath(data, NULL);
#endif
    free(data);
    if (!canonical)
        fail(e, "Unable to canonicalize service data directory.");
    return canonical;
}
// The hash keeps socket paths short; it is not an authentication secret.
// Owner-only filesystem permissions or the named-pipe DACL provide isolation.
static char *endpoint(const char *directory) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    char hex[65];
    if (!EVP_Digest(directory, strlen(directory), digest, &n, EVP_sha256(), NULL) || n != 32)
        return NULL;
    for (unsigned i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
#ifdef _WIN32
    wchar_t *sid = user_sid();
    char *u = sid ? utf8(sid) : NULL;
    if (sid)
        LocalFree(sid);
    if (!u)
        return NULL;
    size_t size = strlen(u) + strlen(hex) + 32;
    char *path = malloc(size);
    if (path)
        snprintf(path, size, "\\\\.\\pipe\\Blitz-%s-%s", u, hex);
    free(u);
    return path;
#else
    char root[64];
    snprintf(root, sizeof(root), "/tmp/blitz-%lu", (unsigned long)getuid());
    if (mkdir(root, 0700) && errno != EEXIST)
        return NULL;
    struct stat st;
    if (lstat(root, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) != 0)
        return NULL;
    char *path = malloc(104);
    if (path)
        snprintf(path, 104, "%s/%.32s.sock", root, hex);
    return path;
#endif
}
void ipc_sleep(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    while (nanosleep(&t, &t) && errno == EINTR) {
    }
#endif
}
void ipc_close(ipc_handle_t h) {
    if (h == IPC_INVALID)
        return;
#ifdef _WIN32
    CancelIoEx(h, NULL);
    CloseHandle(h);
#else
    close(h);
#endif
}
// Stream reads/writes may be short or interrupted. Framing is complete only
// after every requested byte transfers; partial frames cannot be parsed as JSON.
static int transfer(ipc_handle_t h, void *data, size_t size, int writing) {
    char *p = data;
    while (size) {
#ifdef _WIN32
        OVERLAPPED ov = {0};
        ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!ov.hEvent)
            return -1;
        DWORD count = 0;
        BOOL ok =
            writing ? WriteFile(h, p, (DWORD)size, &count, &ov) : ReadFile(h, p, (DWORD)size, &count, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 12000) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &count, TRUE);
                CloseHandle(ov.hEvent);
                return -1;
            }
            ok = GetOverlappedResult(h, &ov, &count, FALSE);
        }
        CloseHandle(ov.hEvent);
        if (!ok || !count)
            return -1;
#else
        ssize_t count = writing ? send(h, p, size, 0) : recv(h, p, size, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
#endif
        p += count;
        size -= (size_t)count;
    }
    return 0;
}
// Both processes run on the same machine, so length prefixes use native byte
// order. The prefix counts UTF-8 bytes, excluding itself and any NUL terminator.
int ipc_send(ipc_handle_t h, const char *text, size_t size) {
    if (!size || size > IPC_FRAME_LIMIT)
        return -1;
    uint32_t n = (uint32_t)size;
    return transfer(h, &n, sizeof(n), 1) || transfer(h, (void *)text, size, 1) ? -1 : 0;
}
char *ipc_receive(ipc_handle_t h, size_t *size) {
    uint32_t n = 0;
    if (transfer(h, &n, sizeof(n), 0) || !n || n > IPC_FRAME_LIMIT)
        return NULL;
    char *text = malloc((size_t)n + 1);
    if (!text)
        return NULL;
    if (transfer(h, text, n, 0)) {
        free(text);
        return NULL;
    }
    text[n] = 0;
    *size = n;
    return text;
}
#ifndef _WIN32
static void socket_options(int fd) {
    struct timeval t = {12, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}
#endif
ipc_handle_t ipc_connect(const char *directory, downloader_error_t *e) {
    char *path = endpoint(directory);
    ipc_handle_t h = IPC_INVALID;
    if (!path) {
        fail(e, "Unable to resolve private service endpoint.");
        return h;
    }
#ifdef _WIN32
    wchar_t *w = wide(path);
    if (w) {
        uint64_t deadline = actions_monotonic_ms() + 500;
        do {
            h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED,
                            NULL);
            if (h != IPC_INVALID)
                break;
            DWORD error = GetLastError();
            if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND)
                break;
            WaitNamedPipeW(w, 50);
            Sleep(10);
        } while (actions_monotonic_ms() < deadline);
    }
    free(w);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    if (strlen(path) < sizeof(addr.sun_path) && fd >= 0) {
        strcpy(addr.sun_path, path);
        socket_options(fd);
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        if (rc && (errno == EINPROGRESS || errno == EAGAIN)) {
            struct pollfd p = {fd, POLLOUT, 0};
            int error = 0;
            socklen_t n = sizeof(error);
            if (poll(&p, 1, 200) > 0 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &n) && !error)
                rc = 0;
        }
        fcntl(fd, F_SETFL, flags);
        if (!rc)
            h = fd;
    }
    if (h == IPC_INVALID && fd >= 0)
        close(fd);
#endif
    free(path);
    if (h == IPC_INVALID)
        fail(e, "Blitz service is not available.");
    return h;
}
struct ipc_listener {
    char *path;
#ifdef _WIN32
    ipc_handle_t pending;
    OVERLAPPED ov;
    PSECURITY_DESCRIPTOR descriptor;
#else
    int fd;
#endif
};
int ipc_listen(const char *directory, ipc_listener_t **out, downloader_error_t *e) {
    ipc_listener_t *l = calloc(1, sizeof(*l));
    if (!l)
        return fail(e, "Unable to allocate listener.");
    l->path = endpoint(directory);
#ifdef _WIN32
    l->pending = IPC_INVALID;
    l->ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    wchar_t *sid = user_sid();
    wchar_t sddl[256];
    if (sid)
        swprintf(sddl, 256, L"D:P(A;;GA;;;%ls)", sid);
    int ok = sid && ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1,
                                                                         &l->descriptor, NULL);
    if (sid)
        LocalFree(sid);
    if (!l->path || !l->ov.hEvent || !ok) {
        ipc_listener_close(l);
        return fail(e, "Unable to restrict named pipe to the current user.");
    }
#else
    l->fd = -1;
    if (!l->path) {
        ipc_listener_close(l);
        return fail(e, "Unable to create private socket directory.");
    }
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    if (strlen(l->path) >= sizeof(addr.sun_path)) {
        ipc_listener_close(l);
        return fail(e, "Service socket path is too long.");
    }
    strcpy(addr.sun_path, l->path);
    unlink(l->path);
    l->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l->fd < 0 || bind(l->fd, (struct sockaddr *)&addr, sizeof(addr)) || chmod(l->path, 0600) ||
        listen(l->fd, 16)) {
        ipc_listener_close(l);
        return fail(e, "Unable to listen on the service socket.");
    }
    fcntl(l->fd, F_SETFD, FD_CLOEXEC);
#endif
    *out = l;
    return 0;
}
ipc_handle_t ipc_accept(ipc_listener_t *l) {
#ifdef _WIN32
    if (l->pending == IPC_INVALID) {
        SECURITY_ATTRIBUTES sa = {sizeof(sa), l->descriptor, FALSE};
        wchar_t *w = wide(l->path);
        l->pending =
            w ? CreateNamedPipeW(w, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                 PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, &sa)
              : IPC_INVALID;
        free(w);
        if (l->pending == IPC_INVALID) {
            ipc_sleep(200);
            return IPC_INVALID;
        }
        ResetEvent(l->ov.hEvent);
        BOOL ok = ConnectNamedPipe(l->pending, &l->ov);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (err == ERROR_PIPE_CONNECTED || ok)
            SetEvent(l->ov.hEvent);
        else if (err != ERROR_IO_PENDING) {
            ipc_close(l->pending);
            l->pending = IPC_INVALID;
            return IPC_INVALID;
        }
    }
    if (WaitForSingleObject(l->ov.hEvent, 200) != WAIT_OBJECT_0)
        return IPC_INVALID;
    HANDLE h = l->pending;
    l->pending = IPC_INVALID;
    return h;
#else
    struct pollfd p = {l->fd, POLLIN, 0};
    if (poll(&p, 1, 200) <= 0)
        return IPC_INVALID;
    int h = accept(l->fd, NULL, NULL);
    if (h >= 0)
        socket_options(h);
    return h;
#endif
}
void ipc_listener_close(ipc_listener_t *l) {
    if (!l)
        return;
#ifdef _WIN32
    if (l->pending != IPC_INVALID) {
        CancelIoEx(l->pending, &l->ov);
        DWORD count;
        GetOverlappedResult(l->pending, &l->ov, &count, TRUE);
        ipc_close(l->pending);
    }
    if (l->ov.hEvent)
        CloseHandle(l->ov.hEvent);
    if (l->descriptor)
        LocalFree(l->descriptor);
#else
    if (l->fd >= 0)
        close(l->fd);
    if (l->path)
        unlink(l->path);
#endif
    free(l->path);
    free(l);
}
char *ipc_executable(void) {
#ifdef _WIN32
    wchar_t w[32768];
    DWORD n = GetModuleFileNameW(NULL, w, 32768);
    return n && n < 32768 ? utf8(w) : NULL;
#elif defined(__APPLE__)
    uint32_t n = 0;
    _NSGetExecutablePath(NULL, &n);
    char *p = malloc(n);
    if (!p)
        return NULL;
    if (_NSGetExecutablePath(p, &n)) {
        free(p);
        return NULL;
    }
    char *r = realpath(p, NULL);
    free(p);
    return r;
#else
    char p[4096];
    ssize_t n = readlink("/proc/self/exe", p, sizeof(p) - 1);
    if (n < 0)
        return NULL;
    p[n] = 0;
    return file_string_copy(p);
#endif
}
int ipc_spawn_service(const char *exe, const downloader_config_t *cfg, downloader_error_t *e) {
    const char *args[9] = {exe, "--service", "--background", "--data-dir", cfg->data_directory, NULL};
    if (cfg->downloads_directory) {
        args[5] = "--downloads-dir";
        args[6] = cfg->downloads_directory;
    }
    return ipc_launch(args, 1, e);
}

int ipc_launch(const char *const *args, int background, downloader_error_t *e) {
    const char *exe = args[0];
#ifdef _WIN32
    wchar_t *application = wide(exe);
    size_t cap = 0;
    for (int i = 0; args[i]; i++)
        cap += strlen(args[i]) * 2 + 4;
    char *cmd = calloc(cap + 1, 1);
    if (!cmd || !application) {
        free(cmd);
        free(application);
        return fail(e, "Unable to allocate service command.");
    }
    size_t pos = 0;
    for (int i = 0; args[i]; i++) {
        cmd[pos++] = '"';
        const char *p = args[i];
        while (*p) {
            size_t slashes = 0;
            while (*p == '\\') {
                slashes++;
                p++;
            }
            size_t count = (*p == '"' || !*p) ? slashes * 2 : slashes;
            while (count--)
                cmd[pos++] = '\\';
            if (*p == '"')
                cmd[pos++] = '\\';
            if (*p)
                cmd[pos++] = *p++;
        }
        cmd[pos++] = '"';
        cmd[pos++] = ' ';
    }
    wchar_t *command = wide(cmd);
    free(cmd);
    STARTUPINFOW si = {0};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {0};
    // Give interactive reviews their own console so the original shell cannot
    // consume the confirmation once Blitz exits to release its executable.
    int review = !background && (!strcmp(args[1], "return") || !strcmp(args[1], "review"));
    BOOL ok = command && CreateProcessW(application, command, NULL, NULL, FALSE,
                                        background ? CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP : review ? CREATE_NEW_CONSOLE : 0, NULL, NULL, &si, &pi);
    free(command);
    free(application);
    if (!ok)
        return fail(e, "Unable to launch Blitz process.");
    CloseHandle(pi.hThread);
    DWORD status = 0;
    if (!background && !review) {
        if (WaitForSingleObject(pi.hProcess, INFINITE) != WAIT_OBJECT_0 ||
            !GetExitCodeProcess(pi.hProcess, &status)) status = 1;
    }
    CloseHandle(pi.hProcess);
    if (status) return fail(e, "Unable to change the update preference.");
#else
    if (!background) {
        execv(exe, (char *const *)args);
        return fail(e, "Unable to launch Blitz updater.");
    }
    // Enumerate before fork: the configured descriptor limit can exceed a
    // million on desktop systems. Closing that entire range delays startup.
    DIR *descriptors = opendir("/dev/fd");
    if (!descriptors)
        descriptors = opendir("/proc/self/fd");
    if (!descriptors)
        return fail(e, "Unable to enumerate inherited descriptors.");
    int *to_close = NULL;
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(descriptors)) != NULL) {
        char *end = NULL;
        long descriptor = strtol(entry->d_name, &end, 10);
        if (!*entry->d_name || *end || descriptor < 3 || descriptor > INT_MAX)
            continue;
        int *grown = realloc(to_close, (count + 1) * sizeof(*to_close));
        if (!grown) {
            free(to_close);
            closedir(descriptors);
            return fail(e, "Unable to track inherited descriptors.");
        }
        to_close = grown;
        to_close[count++] = (int)descriptor;
    }
    closedir(descriptors);
    pid_t pid = fork();
    if (pid < 0) {
        free(to_close);
        return fail(e, "Unable to launch service.");
    }
    if (!pid) {
        if (setsid() < 0)
            _exit(126);
        pid_t child = fork();
        if (child < 0)
            _exit(126);
        if (child)
            _exit(0);
        int fd = open("/dev/null", O_RDWR);
        if (fd < 0)
            _exit(126);
        for (int i = 0; i < 3; i++)
            if (dup2(fd, i) < 0)
                _exit(126);
        if (fd > 2)
            close(fd);
        // Chromium may give a native host auxiliary descriptors in addition to
        // stdin/stdout. A detached service must not keep any browser transport
        // alive after the native host exits.
        for (size_t i = 0; i < count; i++)
            close(to_close[i]);
        execv(exe, (char *const *)args);
        _exit(127);
    }
    free(to_close);
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return fail(e, "Unable to wait for service launcher.");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return fail(e, "Unable to detach service.");
#endif
    return 0;
}

int ipc_redirect_log(const downloader_config_t *config, downloader_error_t *e) {
    char *directory = ipc_data_directory(config, e);
    if (!directory)
        return -1;
    char *path = file_join(directory, "service.log");
    free(directory);
#ifdef _WIN32
    // CREATE_NO_WINDOW can leave stderr with CRT descriptor -2. Reopen the
    // stream itself instead of passing that invalid descriptor to _dup2.
    wchar_t *w = path ? wide(path) : NULL;
    FILE *log = w ? _wfreopen(w, L"ab", stderr) : NULL;
    free(w);
    free(path);
    return log ? 0 : fail(e, "Unable to open service.log.");
#else
    FILE *log = path ? file_open(path, "ab", NULL) : NULL;
    free(path);
    if (!log)
        return fail(e, "Unable to open service.log.");
    int rc = dup2(fileno(log), fileno(stderr));
    fclose(log);
    return rc < 0 ? fail(e, "Unable to redirect service diagnostics.") : 0;
#endif
}

int ipc_main(int (*run)(int, char **), int argc, char **argv) {
#ifdef _WIN32
    int count = 0;
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!w)
        return EXIT_FAILURE;
    char **args = calloc((size_t)count + 1, sizeof(*args));
    int ok = args != NULL;
    for (int i = 0; ok && i < count; i++)
        if (!(args[i] = utf8(w[i])))
            ok = 0;
    LocalFree(w);
    int rc = ok ? run(count, args) : EXIT_FAILURE;
    if (args) {
        for (int i = 0; i < count; i++)
            free(args[i]);
        free(args);
    }
    return rc;
#else
    return run(argc, argv);
#endif
}

// Compare directory identity rather than spelling: trailing separators, links,
// or Windows path casing must not create a false override conflict.
int ipc_same_directory(const char *first, const char *second) {
    if (!strcmp(first, second))
        return 1;
#ifdef _WIN32
    wchar_t *a = wide(first), *b = wide(second);
    HANDLE ha = a ? CreateFileW(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL)
                  : INVALID_HANDLE_VALUE;
    HANDLE hb = b ? CreateFileW(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL)
                  : INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int equal = ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE &&
                GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
                ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
    if (ha != INVALID_HANDLE_VALUE)
        CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE)
        CloseHandle(hb);
    free(a);
    free(b);
    return equal;
#else
    char *a = realpath(first, NULL), *b = realpath(second, NULL);
    int equal = a && b && !strcmp(a, b);
    free(a);
    free(b);
    return equal;
#endif
}
