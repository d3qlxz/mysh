#ifndef TERM_H
#define TERM_H

void init_terminal_signals(int interactive);
void history_add(const char *line);
int read_command_line(char *out, int max_len, int interactive, const char *prompt);

#endif