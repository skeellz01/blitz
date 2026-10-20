// Exercise the actual renderer's internal clipping against Notcurses' column
// measurement, without requiring a terminal or starting the downloader.
#include "../tui.c"
#include <stdlib.h>
#define CHECK(expression) do { if (!(expression)) { \
    fprintf(stderr, "Check failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); abort(); \
} } while (0)

int main(void) {
    CHECK(setlocale(LC_ALL, "") != NULL);
    const char *examples[] = {"文件.zip", "e\xcc\x81" "cole.zip", "very-long-filename.tar.gz", "name\033[31m\nfile", "🌍download.zip"};
    char output[128];
    for (size_t i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        for (int columns = 0; columns < 24; columns++) {
            clipped(examples[i], output, sizeof(output), columns, 0);
            int valid = 0, width = 0;
            CHECK(ncstrwidth(output, &valid, &width) >= 0);
            CHECK(width <= columns && valid == (int)strlen(output));
            CHECK(strchr(output, '\033') == NULL && strchr(output, '\n') == NULL);
        }
    }
    clipped("文件.zip", output, sizeof(output), 3, 0);
    CHECK(strcmp(output, "文…") == 0);
    clipped("long-file", output, sizeof(output), 5, 1);
    CHECK(strcmp(output, "long~") == 0);
    ui_t input = {0};
    input.draft = file_string_copy("/an/absolute/directory/");
    input.input_cursor = strlen(input.draft);
    ncinput event = {.id='x'};
    for (int i = 0; i < 300; i++) CHECK(edit_input(&input, &event) == 0);
    CHECK(strlen(input.draft) == 300 + strlen("/an/absolute/directory/") && strncmp(input.draft, "/an/absolute/directory/", 22) == 0);
    event.id = NCKEY_HOME; CHECK(edit_input(&input, &event) == 0 && input.input_cursor == 0);
    event.id = 'n'; CHECK(edit_input(&input, &event) == 0 && input.draft[0] == 'n');
    event.id = NCKEY_DEL; CHECK(edit_input(&input, &event) == 0 && input.draft[1] == 'a');
    event.id = NCKEY_END; CHECK(edit_input(&input, &event) == 0);
    event.id = 21; CHECK(edit_input(&input, &event) == 0 && !*input.draft);
    event.id = 'e'; CHECK(edit_input(&input, &event) == 0);
    event.id = 0x301; CHECK(edit_input(&input, &event) == 0);
    event.id = NCKEY_BACKSPACE; CHECK(edit_input(&input, &event) == 0 && !*input.draft);
    event.id = 1000; CHECK(edit_input(&input, &event) == 0 && !strcmp(input.draft, "Ϩ"));
    free(input.draft);
    puts("Notcurses Unicode clipping and lossless long-input editing passed.");
    return 0;
}
