#include "exec.h"
#include "builtins.h"
#include "jobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>

struct SavedStdio {
    int fd[2];
    int was_closed[2];
};

static void reset_child_signals(void){
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);
    sigaction(SIGTTIN, &sa, NULL);
    sigaction(SIGTTOU, &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);
}

static void detach_subshell_tty(struct ShellCtx *ctx){
    if(ctx->tty_fd > STDERR_FILENO){
        close(ctx->tty_fd);
    }
    ctx->tty_fd = -1;
    ctx->is_subshell = 1;
    ctx->interactive = 0;
    ctx->job_control = 0;
}

static int safe_pipe(int pfd[2]){
    if(pipe(pfd) == -1) return -1;
    for(int k = 0; k < 2; k++){
        if(pfd[k] < 3){
            int nf = fcntl(pfd[k], F_DUPFD, 3);
            if(nf == -1){
                close(pfd[0]);
                close(pfd[1]);
                return -1;
            }
            close(pfd[k]);
            pfd[k] = nf;
        }
    }
    return 0;
}

static int redirect_devnull_stdin(void){
    int fd = open("/dev/null", O_RDONLY);
    if(fd == -1) return -1;
    if(fd != STDIN_FILENO){
        if(dup2(fd, STDIN_FILENO) == -1){
            close(fd);
            return -1;
        }
        close(fd);
    }
    return 0;
}

static int apply_redirs(const struct Redir *redirs, int count){
    for(int i = 0; i < count; i++){
        int fd = -1;
        int target = -1;
        if(redirs[i].type == R_IN){
            fd = open(redirs[i].file, O_RDONLY);
            target = STDIN_FILENO;
        } else if(redirs[i].type == R_OUT){
            fd = open(redirs[i].file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            target = STDOUT_FILENO;
        } else {
            fd = open(redirs[i].file, O_WRONLY | O_CREAT | O_APPEND, 0666);
            target = STDOUT_FILENO;
        }
        if(fd == -1){
            fprintf(stderr, "mysh: %s: %s\n", redirs[i].file, strerror(errno));
            return -1;
        }
        if(fd != target){
            if(dup2(fd, target) == -1){
                perror("mysh: dup2");
                close(fd);
                return -1;
            }
            close(fd);
        }
    }
    return 0;
}

static int save_stdio(struct SavedStdio *s){
    s->fd[0] = -1;
    s->fd[1] = -1;
    s->was_closed[0] = 0;
    s->was_closed[1] = 0;

    for(int k = 0; k < 2; k++){
        int d = fcntl(k, F_DUPFD_CLOEXEC, 10);
        if(d == -1){
            if(errno == EBADF){
                s->was_closed[k] = 1;
            } else {
                if(s->fd[0] != -1) close(s->fd[0]);
                s->fd[0] = -1;
                return -1;
            }
        } else {
            s->fd[k] = d;
        }
    }
    return 0;
}

static void restore_stdio(struct SavedStdio *s){
    for(int k = 0; k < 2; k++){
        if(s->fd[k] != -1){
            dup2(s->fd[k], k);
            close(s->fd[k]);
            s->fd[k] = -1;
        } else if(s->was_closed[k]){
            close(k);
            s->was_closed[k] = 0;
        }
    }
}

static void report_bg_job(const struct ShellCtx *ctx, int id, pid_t pid){
    if(!ctx->interactive || ctx->is_subshell) return;
    if(id > 0){
        printf("[%d] %d\n", id, (int)pid);
    } else {
        fprintf(stderr, "mysh: jobs: таблица задач переполнена (pid %d)\n", (int)pid);
    }
}

static void exec_external(const struct Node *node){
    const char *cmd = node->argv[0];
    if(!cmd || cmd[0] == '\0'){
        fprintf(stderr, "mysh: : команда не найдена\n");
        _exit(127);
    }

    if(strchr(cmd, '/') != NULL){
        struct stat st;
        if(stat(cmd, &st) == 0 && S_ISDIR(st.st_mode)){
            fprintf(stderr, "mysh: %s: это каталог\n", cmd);
            _exit(126);
        }
    }

    execvp(cmd, node->argv);
    int err = errno;
    if(err == ENOENT){
        if(strchr(cmd, '/') != NULL){
            fprintf(stderr, "mysh: %s: %s\n", cmd, strerror(err));
        } else {
            fprintf(stderr, "mysh: %s: команда не найдена\n", cmd);
        }
        _exit(127);
    }
    fprintf(stderr, "mysh: %s: %s\n", cmd, strerror(err));
    _exit(126);
}

static int exec_simple(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(!node || node->argc == 0) return 0;

    if(!bg && is_builtin(node->argv[0])){
        struct SavedStdio saved;
        if(node->redir_cnt > 0){
            if(save_stdio(&saved) == -1){
                perror("mysh: fcntl");
                return 1;
            }
            if(apply_redirs(node->redirs, node->redir_cnt) == -1){
                restore_stdio(&saved);
                return 1;
            }
        }
        int st = run_builtin(ctx, node);
        int out_err = (fflush(stdout) == EOF) || ferror(stdout);
        clearerr(stdout);
        fflush(stderr);
        if(node->redir_cnt > 0){
            restore_stdio(&saved);
        }
        if(out_err && st == 0 && !ctx->should_exit){
            fprintf(stderr, "mysh: %s: ошибка записи\n", node->argv[0]);
            return 1;
        }
        return st;
    }

    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        return 1;
    }

    if(pid == 0){
        if(ctx->job_control && !ctx->is_subshell){
            setpgid(0, 0);
            if(!bg) tcsetpgrp(ctx->tty_fd, getpid());
        }
        reset_child_signals();

        if(bg && !ctx->interactive){
            redirect_devnull_stdin();
        }
        if(apply_redirs(node->redirs, node->redir_cnt) == -1){
            _exit(1);
        }
        detach_subshell_tty(ctx);
        if(is_builtin(node->argv[0])){
            int st = run_builtin(ctx, node);
            int out_err = (fflush(stdout) == EOF) || ferror(stdout);
            fflush(stderr);
            if(out_err && st == 0 && !ctx->should_exit) _exit(1);
            _exit(ctx->should_exit ? ctx->exit_code : st);
        }
        exec_external(node);
    }

    if(ctx->job_control && !ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[256];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pid);
        return 0;
    }

    return jobs_wait_fg(ctx, pid, &pid, 1, cmd_str);
}

static int exec_subshell(struct ShellCtx *ctx, const struct Node *node, int bg){
    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        return 1;
    }

    if(pid == 0){
        if(ctx->job_control && !ctx->is_subshell){
            setpgid(0, 0);
            if(!bg) tcsetpgrp(ctx->tty_fd, getpid());
        }
        reset_child_signals();

        if(bg && !ctx->interactive){
            redirect_devnull_stdin();
        }
        if(apply_redirs(node->redirs, node->redir_cnt) == -1){
            _exit(1);
        }
        detach_subshell_tty(ctx);
        int st = exec_node(ctx, node->child, 0);
        fflush(stdout);
        fflush(stderr);
        _exit(ctx->should_exit ? ctx->exit_code : st);
    }

    if(ctx->job_control && !ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[256];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pid);
        return 0;
    }

    return jobs_wait_fg(ctx, pid, &pid, 1, cmd_str);
}

static void abort_spawned(const pid_t *pids, int spawned){
    for(int k = 0; k < spawned; k++){
        kill(pids[k], SIGTERM);
    }
    for(int k = 0; k < spawned; k++){
        while(waitpid(pids[k], NULL, 0) == -1 && errno == EINTR){
        }
    }
}

static int exec_pipeline(struct ShellCtx *ctx, const struct Node *node, int bg){
    int count = node->cmd_cnt;
    if(count <= 0) return 0;

    pid_t *pids = (pid_t*)calloc((size_t)count, sizeof(pid_t));
    if(!pids){
        perror("mysh: calloc");
        return 1;
    }

    pid_t pgid = 0;
    int prev_read = -1;
    int spawned = 0;

    for(int i = 0; i < count; i++){
        int pfd[2] = {-1, -1};
        if(i < count - 1){
            if(safe_pipe(pfd) == -1){
                perror("mysh: pipe");
                if(prev_read != -1) close(prev_read);
                if(spawned > 0) abort_spawned(pids, spawned);
                free(pids);
                return 1;
            }
        }

        fflush(NULL);
        pid_t pid = fork();
        if(pid == -1){
            perror("mysh: fork");
            if(prev_read != -1) close(prev_read);
            if(pfd[0] != -1) close(pfd[0]);
            if(pfd[1] != -1) close(pfd[1]);
            if(spawned > 0) abort_spawned(pids, spawned);
            free(pids);
            return 1;
        }

        if(pid == 0){
            if(ctx->job_control && !ctx->is_subshell){
                pid_t target_pgid = (pgid == 0) ? getpid() : pgid;
                setpgid(0, target_pgid);
                if(!bg) tcsetpgrp(ctx->tty_fd, target_pgid);
            }
            reset_child_signals();

            if(prev_read != -1){
                if(dup2(prev_read, STDIN_FILENO) == -1){
                    perror("mysh: dup2");
                    _exit(1);
                }
                close(prev_read);
            } else if(bg && !ctx->interactive){
                redirect_devnull_stdin();
            }

            if(pfd[1] != -1){
                close(pfd[0]);
                if(dup2(pfd[1], STDOUT_FILENO) == -1){
                    perror("mysh: dup2");
                    _exit(1);
                }
                close(pfd[1]);
            }

            detach_subshell_tty(ctx);
            const struct Node *stage = node->cmds[i];

            if(stage->type == NODE_SUBSHELL){
                if(apply_redirs(stage->redirs, stage->redir_cnt) == -1){
                    _exit(1);
                }
                int st = exec_node(ctx, stage->child, 0);
                fflush(stdout);
                fflush(stderr);
                _exit(ctx->should_exit ? ctx->exit_code : st);
            } else if(stage->type == NODE_SIMPLE){
                if(apply_redirs(stage->redirs, stage->redir_cnt) == -1){
                    _exit(1);
                }
                if(is_builtin(stage->argv[0])){
                    int st = run_builtin(ctx, stage);
                    int out_err = (fflush(stdout) == EOF) || ferror(stdout);
                    fflush(stderr);
                    if(out_err && st == 0 && !ctx->should_exit) _exit(1);
                    _exit(ctx->should_exit ? ctx->exit_code : st);
                }
                exec_external(stage);
            }
            _exit(1);
        }

        pids[i] = pid;
        spawned++;
        if(pgid == 0) pgid = pid;
        if(ctx->job_control && !ctx->is_subshell){
            setpgid(pid, pgid);
        }
        if(prev_read != -1) close(prev_read);
        if(pfd[1] != -1){
            close(pfd[1]);
            prev_read = pfd[0];
        } else {
            prev_read = -1;
        }
    }

    char cmd_str[256];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pgid, pids, count, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pids[count - 1]);
        free(pids);
        return 0;
    }

    int st = jobs_wait_fg(ctx, pgid, pids, count, cmd_str);
    free(pids);
    return st;
}

static int exec_bg_wrapper(struct ShellCtx *ctx, const struct Node *node){
    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        return 1;
    }
    if(pid == 0){
        if(ctx->job_control && !ctx->is_subshell){
            setpgid(0, 0);
        }
        reset_child_signals();
        if(!ctx->interactive){
            redirect_devnull_stdin();
        }
        detach_subshell_tty(ctx);
        int st = exec_node(ctx, node, 0);
        fflush(stdout);
        fflush(stderr);
        _exit(ctx->should_exit ? ctx->exit_code : st);
    }

    if(ctx->job_control && !ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[256];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));
    int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
    report_bg_job(ctx, id, pid);
    return 0;
}

static int exec_and_or(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(bg){
        return exec_bg_wrapper(ctx, node);
    }
    int st = exec_node(ctx, node->left, 0);
    ctx->last_status = st;
    if(ctx->should_exit || ctx->interrupted) return st;

    if(node->op == TOK_AND){
        if(st == 0){
            st = exec_node(ctx, node->right, 0);
            ctx->last_status = st;
        }
        return st;
    }
    if(node->op == TOK_OR){
        if(st != 0){
            st = exec_node(ctx, node->right, 0);
            ctx->last_status = st;
        }
        return st;
    }
    return st;
}

static int exec_list(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(bg){
        return exec_bg_wrapper(ctx, node);
    }
    int st = ctx->last_status;
    for(int i = 0; i < node->item_cnt; i++){
        if(ctx->should_exit || ctx->interrupted) break;
        st = exec_node(ctx, node->items[i].cmd, node->items[i].bg);
        ctx->last_status = st;
    }
    return st;
}

int exec_node(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(!node) return ctx->last_status;
    if(node->type == NODE_SIMPLE) return exec_simple(ctx, node, bg);
    if(node->type == NODE_SUBSHELL) return exec_subshell(ctx, node, bg);
    if(node->type == NODE_PIPE) return exec_pipeline(ctx, node, bg);
    if(node->type == NODE_AND_OR) return exec_and_or(ctx, node, bg);
    if(node->type == NODE_LIST) return exec_list(ctx, node, bg);
    return 1;
}