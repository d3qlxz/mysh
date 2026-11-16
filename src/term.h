/* term.h - интерфейс ввода в неканоническом режиме и истории */
#ifndef TERM_H
#define TERM_H

#include "shell.h"

void init_terminal_signals(int interactive);
void history_init(struct TermHistory *h);
void history_add(struct TermHistory *h, const char *line);
void history_free(struct TermHistory *h);
int read_command_line(struct TermHistory *h, char *out, int max_len, int interactive, const char *prompt);
int read_heredoc_line(char *out, int max_len, int interactive, const char *prompt);

#endif