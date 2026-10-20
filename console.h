#ifndef BLITZ_CONSOLE_H
#define BLITZ_CONSOLE_H

// Read a complete owned UTF-8 line while servicing events every 100 ms.
// idle returns nonzero after printing a notice so the input prompt is redrawn.
// Returns 1 for a line, 0 for EOF, -1 on failure. Never consumes the next line.
int console_read_line(const char *prompt, char **line, int (*idle)(void *), void *argument);

#endif //BLITZ_CONSOLE_H
