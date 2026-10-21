// Input polling services idle callbacks while the user types or a script waits.
// Download notices and cancellation countdowns must remain responsive at a prompt.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "console.h"
#include "actions.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

int console_read_line(const char *prompt, char **line, int (*idle)(void *), void *argument) {
    if (prompt == NULL || line == NULL) return -1;
    size_t capacity = 128, used = 0;
    char *text = malloc(capacity);
    if (text == NULL) return -1;
    printf("%s", prompt);
    fflush(stdout);
    uint64_t next_tick = 0;
    int result = -1;
#ifdef _WIN32
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    int terminal = GetConsoleMode(input, &mode) != 0;
    if (terminal) {
        SetConsoleOutputCP(CP_UTF8);
        if (!SetConsoleMode(input, mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT))) { free(text); return -1; }
    }
    wchar_t high_surrogate = 0;
#endif
    for (;;) {
        uint64_t now = actions_monotonic_ms();
        if (idle != NULL && now >= next_tick) {
            if (idle(argument)) {
                text[used] = 0;
                printf("%s%s", prompt, text);
                fflush(stdout);
            }
            next_tick = now + 100;
        }
        // Read only this line's bytes so nested prompts and piped menu scripts
        // cannot lose input to buffering performed for a previous prompt.
        char bytes[4];
        size_t count = 0;
#ifdef _WIN32
        if (terminal) {
            DWORD ready = WaitForSingleObject(input, 100);
            if (ready == WAIT_TIMEOUT) continue;
            if (ready != WAIT_OBJECT_0) break;
            INPUT_RECORD event;
            DWORD read;
            if (!ReadConsoleInputW(input, &event, 1, &read)) break;
            if (read == 0 || event.EventType != KEY_EVENT || !event.Event.KeyEvent.bKeyDown) continue;
            wchar_t c = event.Event.KeyEvent.uChar.UnicodeChar;
            if (c == 0) continue;
            if (c == 4 || c == 26) { result = used != 0 ? 1 : 0; break; }
            if (c == L'\r' || c == L'\n') { puts(""); result = 1; break; }
            if (c == L'\b') {
                if (used != 0) {
                    do { used--; } while (used > 0 && ((unsigned char) text[used] & 0xc0) == 0x80);
                    printf("\b \b"); fflush(stdout);
                }
                continue;
            }
            if (c >= 0xd800 && c <= 0xdbff) { high_surrogate = c; continue; }
            wchar_t wide[2] = {c, 0};
            int length = 1;
            if (high_surrogate != 0) { wide[0] = high_surrogate; wide[1] = c; length = 2; high_surrogate = 0; }
            int converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, length, bytes, sizeof(bytes), NULL, NULL);
            if (converted <= 0) continue;
            count = (size_t) converted;
            fwrite(bytes, 1, count, stdout); fflush(stdout);
        } else {
            if (GetFileType(input) == FILE_TYPE_PIPE) {
                DWORD available = 0;
                if (!PeekNamedPipe(input, NULL, 0, NULL, &available, NULL)) {
                    if (GetLastError() == ERROR_BROKEN_PIPE) result = used != 0 ? 1 : 0;
                    break;
                }
                if (available == 0) { Sleep(100); continue; }
            }
            DWORD read;
            if (!ReadFile(input, bytes, 1, &read, NULL)) {
                if (GetLastError() == ERROR_BROKEN_PIPE) result = used != 0 ? 1 : 0;
                break;
            }
            if (read == 0) { result = used != 0 ? 1 : 0; break; }
            count = read;
        }
#else
        struct pollfd input = {STDIN_FILENO, POLLIN, 0};
        int ready = poll(&input, 1, 100);
        if (ready < 0) { if (errno == EINTR) continue; break; }
        if (ready == 0) continue;
        ssize_t read_count = read(STDIN_FILENO, bytes, 1);
        if (read_count < 0) { if (errno == EINTR) continue; break; }
        if (read_count == 0) { result = used != 0 ? 1 : 0; break; }
        count = (size_t) read_count;
#endif
        if (count == 1 && bytes[0] == '\n') { result = 1; break; }
        if (memchr(bytes, 0, count) != NULL) break;
        if (count >= capacity - used) {
            if (capacity > SIZE_MAX / 2) break;
            char *grown = realloc(text, capacity * 2);
            if (grown == NULL) break;
            text = grown;
            capacity *= 2;
        }
        memcpy(text + used, bytes, count);
        used += count;
    }
#ifdef _WIN32
    if (terminal) SetConsoleMode(input, mode);
#endif
    if (result != 1) { free(text); return result; }
    if (used > 0 && text[used - 1] == '\r') used--;
    text[used] = 0;
    *line = text;
    return 1;
}
