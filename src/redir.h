/* redir.h - интерфейс перенаправлений и раскрытия слов */
#ifndef REDIR_H
#define REDIR_H

#include "shell.h"
#include "parser.h"

struct SavedFdEntry {
    int orig_fd;
    int saved_fd;
    int was_closed;
};

struct SavedFds {
    struct SavedFdEntry *items;
    int count;
};

char* expand_word(const struct ShellCtx *ctx, const char *src);
char* expand_heredoc_body(const struct ShellCtx *ctx, const char *src);
int safe_pipe(int pfd[2]);
int redirect_devnull_stdin(void);
int apply_redirs(const struct ShellCtx *ctx, const struct Redir *redirs, int count);
int save_redir_fds(struct SavedFds *s, const struct Redir *redirs, int count);
void restore_fds(struct SavedFds *s);

#endif