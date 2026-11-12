/* shell.h - общие константы и контекст интерпретатора */
#ifndef SHELL_H
#define SHELL_H

#include <sys/types.h>

#define EXIT_OK           0
#define EXIT_ERR          1
#define EXIT_SYNTAX       2
#define EXIT_CANNOT_EXEC  126
#define EXIT_NOT_FOUND    127
#define EXIT_SIG_BASE     128

#define EXP_MARK          '\x01'

#define HIST_MAX          100
#define LINE_MAX_LEN      4096

#define PIPE_MIN_FD       3
#define TTY_DUP_MIN_FD    10
#define FD_SAVE_MIN_FD    20

struct TermHistory {
    char *items[HIST_MAX];
    int count;
};

struct ShellCtx {
    int interactive;
    int job_control;
    int is_subshell;
    int tty_fd;
    pid_t shell_pgid;
    pid_t root_pid;
    int last_status;
    int should_exit;
    int exit_code;
    int interrupted;
    int exit_warned;
    struct TermHistory hist;
};

#endif