// Select the process role before opening a client: a service owns downloads,
// an ordinary terminal attaches to it, and standalone mode owns a local downloader.
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client.h"
#include "update.h"
#include "console.h"
#include "service.h"
#include "browser.h"
#ifdef BLITZ_HAS_TUI
#include "tui.h"
#endif
#ifdef _WIN32
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif
#ifdef BLITZ_CONSOLE_TESTING
#include "tests/console_services.h"
#endif

typedef struct {
    blitz_client_t *context;
    int countdown;
    int64_t displayed_seconds;
    uint64_t next_clock;
} console_events_t;
static console_events_t console_events;

// Idle input callbacks drain notices and redraw countdowns without requiring
// another keystroke. The client decides whether these events are local or remote.
static int menu_events(void *argument) {
    console_events_t *events = argument;
    downloader_notice_t notice;
    int printed = 0;
    static char last_update[40];
    const char *tag = update_available(client_data_directory(events->context));
    if (*tag && strcmp(last_update, tag)) {
        snprintf(last_update, sizeof(last_update), "%s", tag);
        printf("\n[Blitz] %s available. Choose u to review it.\n", tag);
        printed = 1;
    }
    while (client_next_notice(events->context, &notice, NULL) == 1) {
        if (notice.kind == DOWNLOAD_NOTICE_COMPLETED)
            printf("\n[Blitz] Download #%" PRIu64 " completed: %s\n", notice.id, notice.message);
        else if (notice.kind == DOWNLOAD_NOTICE_NEEDS_ATTENTION)
            printf("\n[Blitz] Download #%" PRIu64 " needs attention: %s Select Retry/resume by ID to review.\n", notice.id, notice.message);
        else if (notice.kind == DOWNLOAD_NOTICE_ACTION_FAILED && notice.id != 0)
            printf("\n[Blitz] Download #%" PRIu64 " action failed: %s\n", notice.id, notice.message);
        else if (notice.kind == DOWNLOAD_NOTICE_ACTION_FAILED)
            printf("\n[Blitz] On-complete action failed: %s\n", notice.message);
        else printf("\n[Blitz] %s\n", notice.message);
        if (notice.kind == DOWNLOAD_NOTICE_COUNTDOWN) events->displayed_seconds = 60;
        printed = 1;
    }
    uint64_t now = actions_monotonic_ms();
    // A late opener result may arrive during another run's on-complete countdown.
    // Read current scheduler state rather than clearing a timer from old notices.
    if (printed || (events->countdown && now >= events->next_clock)) {
        events->next_clock = now + 1000;
        downloader_snapshot_t state = {0};
        if (client_history(events->context, &state, NULL) == 0) {
            int64_t seconds = state.countdown_ms < 0 ? -1 : (state.countdown_ms + 999) / 1000;
            events->countdown = seconds >= 0;
            if (seconds >= 0 && seconds != events->displayed_seconds) {
                printf("\n[Blitz] %s in %" PRId64 " seconds. Type :cancel to cancel.\n",
                       settings_action_name(state.enabled_action), seconds);
                events->displayed_seconds = seconds;
                printed = 1;
            }
        }
        downloader_snapshot_clear(&state);
    }
    return printed;
}

static int read_line(const char *prompt, char **line) {
    for (;;) {
        int result = console_read_line(prompt, line, menu_events, &console_events);
        if (result <= 0 || strcmp(*line, ":cancel") != 0) return result;
        downloader_error_t error = {0};
        if (client_disable_on_complete_action(console_events.context, &error) != 0) fprintf(stderr, "%s\n", error.message);
        else puts("On-complete action disabled.");
        free(*line);
        *line = NULL;
    }
}

// Edit a copy. Only a validated, durable save replaces the scheduler's settings.
static int settings_menu(blitz_client_t *context) {
    downloader_error_t error = {0};
    settings_t settings = {0};
    char *override = NULL;
    if (client_get_settings(context, &settings, &override, &error) != 0) {
        fprintf(stderr, "%s\n", error.message);
        return 1;
    }
    printf("\nSaved download directory: %s\nOn-complete action: %s\n", settings.download_directory,
           settings_action_name(settings.completion_action));
    if (*override != 0) printf("Active session --downloads-dir override: %s\n", override);
    puts("On-complete preferences require explicit enabling for each queue run.");
    puts("1. Change directory\n2. Reset directory to platform default\n3. Change on-complete action\n4. Back");
    char *choice = NULL;
    int read = read_line("Settings choice: ", &choice);
    int changed = 0;
    if (read > 0 && strcmp(choice, "1") == 0) {
        char *directory = NULL;
        read = read_line("Absolute download directory: ", &directory);
        if (read > 0) { free(settings.download_directory); settings.download_directory = directory; changed = 1; }
    } else if (read > 0 && strcmp(choice, "2") == 0) {
        settings_t defaults = {0};
        settings_error_t detail = {0};
        if (settings_defaults(&defaults, &detail) != 0) fprintf(stderr, "%s\n", detail.message);
        else { free(settings.download_directory); settings.download_directory = defaults.download_directory; changed = 1; }
    } else if (read > 0 && strcmp(choice, "3") == 0) {
        puts("0. Do nothing\n1. Open file\n2. Shut down\n3. Restart");
        char *action = NULL;
        read = read_line("On-complete action: ", &action);
        if (read > 0 && strlen(action) == 1 && action[0] >= '0' && action[0] <= '3') {
            settings.completion_action = (completion_action_t) (action[0] - '0');
            changed = 1;
        } else if (read > 0) puts("Choose an action from 0 to 3.");
        free(action);
    }
    if (changed) {
        if (client_update_settings(context, &settings, &error) != 0) fprintf(stderr, "%s\n", error.message);
        else puts("Settings saved. Directory changes apply to new jobs; on-complete actions remain disabled.");
    }
    settings_clear(&settings);
    free(override);
    free(choice);
    return read;
}

static int restart_service_menu(blitz_client_t *context) {
    if (!client_is_remote(context)) { puts("Standalone mode has no background service to restart."); return 1; }
    puts("Restart service finishes current requests and saves checkpoints. Active downloads stay paused.");
    puts("Other attached clients may disconnect. Press Space after restarting to resume a selected download.");
    char *answer = NULL;
    int read = read_line("Restart background service? [y/N]: ", &answer);
    int confirmed = read > 0 && (!strcmp(answer, "y") || !strcmp(answer, "Y"));
    free(answer);
    while (confirmed) {
        downloader_error_t error = {0};
        puts("Finishing requests and saving checkpoints. Please wait...");
        fflush(stdout);
        if (!client_restart_service(context, &error)) {
            puts("Service updated. Active downloads are paused until explicitly resumed.");
            break;
        }
        fprintf(stderr, "%s\n", error.message);
        answer = NULL;
        read = read_line("Retry Restart service? [y/N]: ", &answer);
        confirmed = read > 0 && (!strcmp(answer, "y") || !strcmp(answer, "Y"));
        free(answer);
    }
    return read;
}

static int browser_menu(blitz_client_t *context) {
    browser_setup_t setup = {0};
    downloader_error_t error = {0};
    if (browser_setup_open_client(context, &setup, &error)) { fprintf(stderr, "%s\n", error.message); return 1; }
    browser_t browser = BROWSER_CHROME;
    for (unsigned i = 0; i < BROWSER_COUNT; i++)
        if (setup.browsers[i]) { browser = (browser_t)i; break; }
    int read = 1, registered = 0;
    for (;;) {
        puts("\nBrowser integration");
        for (unsigned i = 0; i < BROWSER_COUNT; i++)
            printf("%u. %s%s%s\n", i + 1, browser_name((browser_t)i), setup.browsers[i] ? "" : " (not found)", i == (unsigned)browser ? " [selected]" : "");
        if (browser_store_url(browser)) puts("Approve installation on the store page, then open the Blitz extension popup.");
        else printf("Enable Developer mode, choose Load unpacked, and select:\n%s\n", setup.extension_directory);
        puts("Open the Blitz popup and select Reconnect to confirm Blitz connected.");
        if (setup.conflicting_queue) printf("Browser downloads currently use: %s\nUse this queue switches them to: %s\n", setup.previous_directory, setup.data_directory);
        puts(setup.conflicting_queue ? "5. Use this queue and open browser" : "5. Add extension");
        puts("6. Open browser again\n7. Back");
        char *choice = NULL;
        read = read_line("Browser setup choice: ", &choice);
        if (read <= 0 || !strcmp(choice, "7")) { free(choice); break; }
        if (strlen(choice) == 1 && choice[0] >= '1' && choice[0] <= '4') {
            browser = (browser_t)(choice[0] - '1'); registered = 0;
        } else if (!strcmp(choice, "5")) {
            if (browser_setup_register(&setup, browser, setup.conflicting_queue, NULL, &error)) fprintf(stderr, "%s\n", error.message);
            else {
                registered = 1;
                puts("Bridge configured - finish installation in your browser.");
                if (browser_setup_launch(&setup, browser, NULL, &error)) fprintf(stderr, "%s\n", error.message);
            }
        } else if (!strcmp(choice, "6")) {
            if (!registered) puts("Choose Add extension to register the bridge first.");
            else if (browser_setup_launch(&setup, browser, NULL, &error)) fprintf(stderr, "%s\n", error.message);
        } else puts("Choose a browser or setup action from 1 to 7.");
        free(choice);
    }
    browser_setup_clear(&setup);
    return read;
}

static void print_history(const downloader_snapshot_t *history) {
    if (history->count == 0) puts("No downloads yet.");
    for (size_t i = 0; i < history->count; i++) {
        const db_record_t *record = &history->records[i];
        printf("#%" PRIu64 "  %-9s  %" PRId64 "/", record->id,
               db_status_name(record->status), record->completed_bytes);
        if (record->total_size < 0) printf("unknown");
        else printf("%" PRId64, record->total_size);
        printf(" bytes");
        if (record->status == DB_QUEUED || record->status == DB_PAUSED) {
            size_t position = 1;
            for (size_t j = 0; j < history->count; j++) {
                const db_record_t *other = &history->records[j];
                if ((other->status == DB_QUEUED || other->status == DB_PAUSED) &&
                    other->queue_order < record->queue_order) position++;
            }
            printf("  queue position %zu", position);
        }
        printf("\n    %s\n", record->destination);
        if (*record->error != '\0') printf("    %s\n", record->error);
    }
}

static int parse_id(const char *text, uint64_t *id) {
    if (*text == '\0') return -1;
    uint64_t number = 0;
    while (*text != '\0') {
        if (*text < '0' || *text > '9' || number > (UINT64_MAX - (unsigned) (*text - '0')) / 10) return -1;
        number = number * 10 + (unsigned) (*text++ - '0');
    }
    *id = number;
    return number != 0 ? 0 : -1;
}

static int recover_or_resume(blitz_client_t *context, uint64_t id) {
    downloader_snapshot_t state = {0}; downloader_error_t error = {0};
    if (client_history(context, &state, &error) != 0) { fprintf(stderr, "%s\n", error.message); return 1; }
    const db_record_t *record = NULL;
    for (size_t i = 0; i < state.count; i++) if (state.records[i].id == id) record = &state.records[i];
    if (record == NULL || record->issue == DB_ISSUE_NONE) {
        if (client_resume(context, id, &error) != 0) fprintf(stderr, "%s\n", error.message);
        else puts("Download requeued. Select Start queue if the queue is stopped.");
        downloader_snapshot_clear(&state); return 1;
    }
    printf("\n%s: download #%" PRIu64 "\n%s\n", db_issue_name(record->issue), id, record->error);
    printf("Original file: %s\nOriginal URL: %s\nOriginal size: %" PRId64 " bytes\nOriginal SHA-256: %s\n",
        record->destination, record->effective_url, record->total_size,
        *record->expected_sha256 ? record->expected_sha256 : "not supplied by server");
    printf("Current URL: %s\nCurrent size: %" PRId64 " bytes\nCurrent SHA-256: %s\n",
        record->candidate_effective_url != NULL ? record->candidate_effective_url : "unavailable",
        record->candidate_size, *record->candidate_sha256 ? record->candidate_sha256 : "not supplied by server");
    puts("Original parts are preserved. Restart discards previous progress after the source is revalidated.");
    puts("1. Provide replacement link\n2. Restart current file with its new filename\n3. Cancel download (keep history and parts)\n4. Keep for later [default]");
    downloader_recovery_request_t request = {id, record->issue_revision, DOWNLOAD_RECOVERY_CANCEL, NULL};
    char *choice = NULL, *replacement = NULL;
    int read = read_line("Recovery choice: ", &choice), submit = 0;
    if (read > 0 && strcmp(choice, "1") == 0) {
        read = read_line("Replacement HTTP/HTTPS URL: ", &replacement);
        request.choice = DOWNLOAD_RECOVERY_REPLACE; request.replacement_url = replacement; submit = read > 0;
    } else if (read > 0 && strcmp(choice, "2") == 0) {
        char *answer = NULL;
        read = read_line("Restart from scratch and replace the old progress? [y/N]: ", &answer);
        submit = read > 0 && (strcmp(answer, "y") == 0 || strcmp(answer, "Y") == 0);
        request.choice = DOWNLOAD_RECOVERY_RESTART; free(answer);
    } else if (read > 0 && strcmp(choice, "3") == 0) submit = 1;
    // The copied snapshot pins the displayed revision while the user decides.
    // The scheduler rejects it if the issue has since changed.
    if (submit) {
        if (client_resolve_issue(context, &request, &error) != 0) fprintf(stderr, "%s\n", error.message);
        else puts(request.choice == DOWNLOAD_RECOVERY_CANCEL ? "Download canceled. History and parts kept." :
            "Recovery queued. Select Start queue if the queue is stopped.");
    }
    free(choice); free(replacement); downloader_snapshot_clear(&state);
    return read;
}

static int run(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts("Blitz " BLITZ_VERSION);
        return EXIT_SUCCESS;
    }
    downloader_config_t config = {0};
    int service_mode = 0, stop_service = 0, standalone = 0, background = 0;
    const char *update_mode = NULL;
    int interface_mode = 0; // 0 automatic, 1 TUI, 2 console.
    // Explicit paths are also useful when running isolated integration tests.
    for (int i = 1; i < argc; i++) {
        if (i + 1 < argc && strcmp(argv[i], "--data-dir") == 0) config.data_directory = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--downloads-dir") == 0) config.downloads_directory = argv[++i];
        else if (!update_mode && !strcmp(argv[i], "--update")) update_mode = "review";
        else if (!update_mode && !strcmp(argv[i], "--enable-update-checks")) update_mode = "enable";
        else if (!update_mode && !strcmp(argv[i], "--disable-update-checks")) update_mode = "disable";
        else if (strcmp(argv[i], "--background") == 0) background = 1;
        else if (strcmp(argv[i], "--service") == 0) service_mode = 1;
        else if (strcmp(argv[i], "--stop-service") == 0) stop_service = 1;
        else if (strcmp(argv[i], "--standalone") == 0) standalone = 1;
        else if (strcmp(argv[i], "--tui") == 0 && interface_mode == 0) interface_mode = 1;
        else if (strcmp(argv[i], "--console") == 0 && interface_mode == 0) interface_mode = 2;
        else {
            fprintf(stderr, "Usage: blitz --version | --update | --enable-update-checks | --disable-update-checks\n       blitz [--tui | --console | --service | --stop-service] [--standalone] [--data-dir PATH] [--downloads-dir PATH]\n");
            return EXIT_FAILURE;
        }
    }
    downloader_error_t error = {0};
    if ((service_mode + stop_service + standalone > 1) || ((service_mode || stop_service) && interface_mode)) {
        fputs("Choose either an interface, service, stop-service, or standalone mode.\n", stderr); return EXIT_FAILURE;
    }
    if (update_mode) {
        if (background || service_mode || stop_service) return EXIT_FAILURE;
        if (!strcmp(update_mode, "review") && (!isatty(fileno(stdin)) || !isatty(fileno(stdout)))) {
            fputs("Open an interactive terminal to review updates.\n", stderr);
            return EXIT_FAILURE;
        }
        return update_review(&config, update_mode, interface_mode, standalone);
    }
    if (background && (!service_mode || ipc_redirect_log(&config, &error))) return EXIT_FAILURE;
    if (service_mode || stop_service) {
        int result = service_mode ? blitz_service_run(&config, &error) : blitz_service_stop(&config, &error);
        if (result) fprintf(stderr, "%s\n", error.message);
        return result ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    // An ordinary terminal owns a connection, not download lifetime. Service
    // mode was handled above, before the facade could try to launch another owner.
    client_set_standalone(standalone);
#ifndef BLITZ_HAS_TUI
    if (interface_mode == 1) {
        fputs("This build has no TUI. Rebuild with -DBLITZ_TUI=ON.\n", stderr);
        return EXIT_FAILURE;
    }
#endif
    blitz_client_t *context = NULL;
#ifdef BLITZ_CONSOLE_TESTING
    // This separate test executable always uses fakes, including for on-complete actions.
    if (config.data_directory == NULL) return EXIT_FAILURE;
    downloader_services_t services = console_test_services(config.data_directory);
    int opened = client_open_with_services(&config, &services, &context, &error);
#else
    int opened = client_open(&config, &context, &error);
#endif
    if (opened != 0) {
        fprintf(stderr, "%s\n", error.message);
        return EXIT_FAILURE;
    }
    int interactive = isatty(fileno(stdin)) && isatty(fileno(stdout));
#ifndef BLITZ_CONSOLE_TESTING
    if (interactive) update_check(client_data_directory(context));
#endif
#ifdef BLITZ_HAS_TUI
    const char *term = getenv("TERM");
    int terminal = interactive;
#ifndef _WIN32
    terminal = terminal && term && *term;
#endif
    if (term && !strcmp(term, "dumb")) terminal = 0;
    if (interface_mode == 1 || (interface_mode == 0 && terminal)) {
        int result = terminal ? tui_run(context, &error) : -2;
        if (!terminal) snprintf(error.message, sizeof(error.message), "The TUI requires an interactive terminal.");
        if (result != -2 || interface_mode == 1) {
            if (result == TUI_UPDATE) {
                if (client_close(context, &error)) {
                    fprintf(stderr, "%s\n", error.message);
                    return EXIT_FAILURE;
                }
                return update_review(&config, "return", interface_mode, standalone);
            }
            if (result != 0) fprintf(stderr, "%s\n", error.message);
            // Start at column zero after Blitz restores the saved cursor.
            puts(client_is_remote(context) ? "\nDetached. Downloads continue in the background." : "\nFinishing current requests and saving checkpoints...");
            int closed = client_close(context, &error);
            if (closed != 0) fprintf(stderr, "%s\n", error.message);
            return result == 0 && closed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
        }
        fprintf(stderr, "TUI unavailable: %s. Using console.\n", error.message);
    }
#endif
    console_events.context = context;
    puts("Blitz: 3 active downloads, up to 10 workers per file.");
    puts("Manual jobs wait until you choose Start queue. Captured browser jobs start automatically.");
    if (!client_supports_pause(context)) puts("The background service needs updating for Space pause / resume. Choose 9. Restart service.");
    int exit_status = EXIT_SUCCESS;
    for (;;) {
        downloader_snapshot_t history = {0};
        if (client_history(context, &history, &error) != 0) {
            fprintf(stderr, "%s\n", error.message);
            exit_status = EXIT_FAILURE;
            break;
        }
        if (*history.error != '\0') {
            fprintf(stderr, "Storage error; stopping downloads: %s\n", history.error);
            downloader_snapshot_clear(&history);
            exit_status = EXIT_FAILURE;
            break;
        }
        printf("\nActive: %zu/3 | Queue: %s\n", history.active, history.queue_running ? "running" : "stopped");
        puts("1. New download\n2. History/queue\n3. Retry/resume by ID\n4. Start queue\n5. Exit\n6. Settings\n7. Enable on-complete action for this queue run\n8. Disable on-complete action\n9. Restart service\nb. Browser integration\nc. Clear completed entries (keep files)\nu. Check for updates\nx. Cancel download by ID (keep checkpoints)");
        char *choice = NULL;
        int read = read_line("Choice: ", &choice);
        if (read <= 0) {
            if (read < 0) exit_status = EXIT_FAILURE;
            downloader_snapshot_clear(&history);
            puts(client_is_remote(context) ? "\nDetached. Downloads continue in the background." : "\nFinishing current requests and saving checkpoints...");
            break;
        }
        if (strcmp(choice, "1") == 0) {
            char *url = NULL;
            read = read_line("File URL: ", &url);
            if (read > 0) {
                uint64_t id;
                if (client_add(context, url, &id, &error) == 0)
                    printf("Saved download #%" PRIu64 ".%s\n", id,
                           history.queue_running ? "" : " Select Start queue to begin.");
                else fprintf(stderr, "%s\n", error.message);
            }
            free(url);
        } else if (strcmp(choice, "2") == 0) {
            downloader_snapshot_clear(&history);
            if (client_history(context, &history, &error) == 0) print_history(&history);
            else fprintf(stderr, "%s\n", error.message);
        } else if (strcmp(choice, "3") == 0) {
            char *text = NULL;
            read = read_line("Download ID: ", &text);
            if (read > 0) {
                uint64_t id;
                if (parse_id(text, &id) != 0) fprintf(stderr, "Enter a positive numeric ID.\n");
                else read = recover_or_resume(context, id);
            }
            free(text);
        } else if (strcmp(choice, "4") == 0) {
            if (client_start_queue(context, &error) != 0) fprintf(stderr, "%s\n", error.message);
            else puts("Queue started.");
        } else if (strcmp(choice, "5") == 0) {
            downloader_snapshot_clear(&history);
            if (client_history(context, &history, &error) != 0) {
                fprintf(stderr, "%s\n", error.message);
                read = -1;
            } else if (history.active != 0 && !client_is_remote(context)) {
                char prompt[128];
                snprintf(prompt, sizeof(prompt), "%zu download(s) active. Pause at checkpoints and exit? [y/N]: ", history.active);
                char *answer = NULL;
                read = read_line(prompt, &answer);
                int confirmed = read <= 0 || strcmp(answer, "y") == 0 || strcmp(answer, "Y") == 0;
                free(answer);
                if (!confirmed) {
                    free(choice);
                    downloader_snapshot_clear(&history);
                    continue;
                }
            }
            free(choice);
            downloader_snapshot_clear(&history);
            if (read < 0) exit_status = EXIT_FAILURE;
            puts(client_is_remote(context) ? "Detached. Downloads continue in the background." : "Finishing current requests and saving checkpoints...");
            break;
        } else if (strcmp(choice, "6") == 0) read = settings_menu(context);
        else if (strcmp(choice, "7") == 0) {
            if (client_enable_on_complete_action(context, &error) != 0) fprintf(stderr, "%s\n", error.message);
            else puts("On-complete action enabled. A successful run starts a cancellable 60-second countdown.");
        } else if (strcmp(choice, "8") == 0) {
            if (client_disable_on_complete_action(context, &error) != 0) fprintf(stderr, "%s\n", error.message);
            else puts("On-complete action disabled.");
        } else if (strcmp(choice, "9") == 0) read = restart_service_menu(context);
        else if (strcmp(choice, "b") == 0) read = browser_menu(context);
        else if (strcmp(choice, "x") == 0) {
            if (!client_supports_cancel(context)) {
                puts("The background service needs updating for cancellation. Choose 9. Restart service.");
            } else {
                char *text = NULL;
                read = read_line("Download ID to cancel: ", &text);
                if (read > 0) {
                    uint64_t id;
                    if (parse_id(text, &id)) puts("Enter a positive numeric ID.");
                    else if (client_cancel(context, id, &error)) fprintf(stderr, "%s\n", error.message);
                    else puts("Download canceled. Transfers are stopping; history and completed checkpoints kept. Use Retry/resume to retry.");
                }
                free(text);
            }
        } else if (!strcmp(choice, "u")) {
            if (!interactive) puts("Open a terminal to review updates.");
            else if (!update_supported()) puts("Install the full Blitz release to enable updates.");
            else if (standalone && history.active) puts("Pause standalone downloads before opening updates.");
            else { update_mode = "return"; read = 0; }
        } else if (strcmp(choice, "c") == 0) {
            size_t cleared = 0;
            if (client_clear_completed(context, &cleared, &error) != 0) fprintf(stderr, "%s\n", error.message);
            else printf("Cleared %zu completed entries. Files kept. On-complete action disabled.\n", cleared);
        } else puts("Choose a menu number from 1 to 9, b for browser integration, c to clear completed, u for updates, or x to cancel a download.");
        free(choice);
        downloader_snapshot_clear(&history);
        if (read <= 0) { if (read < 0) exit_status = EXIT_FAILURE; break; }
    }
    fflush(stdout);
    if (client_close(context, &error) != 0) {
        fprintf(stderr, "%s\n", error.message);
        exit_status = EXIT_FAILURE;
    }
    if (update_mode && !exit_status) return update_review(&config, update_mode, interface_mode, standalone);
    return exit_status;
}

int main(int argc, char **argv) { return ipc_main(run, argc, argv); }
