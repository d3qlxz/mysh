/* exec.c - выполнение команд, конвейеров и подоболочек */
#include "exec.h"
#include "redir.h"
#include "builtins.h"
#include "jobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>

#define JOB_STR_BUF_SZ 256

static void expand_argv(const struct ShellCtx *ctx, const struct Node *node, int *out_argc, char ***out_argv){
    char **res = (char**)calloc((size_t)(node->argc + 1), sizeof(char*));
    if(!res){
        perror("mysh: calloc");
        exit(EXIT_ERR);
    }
    int k = 0;
    for(int i = 0; i < node->argc; i++){
        int had_exp = (strchr(node->argv[i], EXP_MARK) != NULL);
        char *val = expand_word(ctx, node->argv[i]);
        if(had_exp && !node->argv_quoted[i] && val[0] == '\0'){
            free(val);
            continue;
        }
        res[k++] = val;
    }
    res[k] = NULL;
    *out_argc = k;
    *out_argv = res;
}

static void free_exp_argv(char **argv, int argc){
    if(!argv) return;
    for(int i = 0; i < argc; i++) free(argv[i]);
    free(argv);
}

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

static int dup2_retry_exec(int oldfd, int newfd){
    int r;
    while((r = dup2(oldfd, newfd)) == -1 && errno == EINTR){
    }
    return r;
}

static void report_bg_job(const struct ShellCtx *ctx, int id, pid_t pid){
    if(!ctx->interactive || ctx->is_subshell) return;
    if(id > 0){
        printf("[%d] %d\n", id, (int)pid);
    } else {
        fprintf(stderr, "mysh: jobs: таблица задач переполнена (pid %d)\n", (int)pid);
    }
}

static void exec_external(int argc, char **argv){
    if(argc <= 0 || !argv || !argv[0] || argv[0][0] == '\0'){
        fprintf(stderr, "mysh: : команда не найдена\n");
        _exit(EXIT_NOT_FOUND);
    }
    const char *cmd = argv[0];

    if(strchr(cmd, '/') != NULL){
        struct stat st;
        if(stat(cmd, &st) == 0 && S_ISDIR(st.st_mode)){
            fprintf(stderr, "mysh: %s: это каталог\n", cmd);
            _exit(EXIT_CANNOT_EXEC);
        }
    }

    execvp(cmd, argv);
    int err = errno;
    if(err == ENOENT){
        if(strchr(cmd, '/') != NULL){
            fprintf(stderr, "mysh: %s: %s\n", cmd, strerror(err));
        } else {
            fprintf(stderr, "mysh: %s: команда не найдена\n", cmd);
        }
        _exit(EXIT_NOT_FOUND);
    }
    fprintf(stderr, "mysh: %s: %s\n", cmd, strerror(err));
    _exit(EXIT_CANNOT_EXEC);
}

static int exec_simple(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(!node || node->argc == 0) return EXIT_OK;

    int exp_argc = 0;
    char **exp_argv = NULL;
    expand_argv(ctx, node, &exp_argc, &exp_argv);

    if(exp_argc == 0){
        ctx->exit_warned = 0;
        free_exp_argv(exp_argv, exp_argc);
        if(node->redir_cnt > 0){
            struct SavedFds saved;
            if(save_redir_fds(&saved, node->redirs, node->redir_cnt) == -1){
                perror("mysh: fcntl");
                return EXIT_ERR;
            }
            int rc = (apply_redirs(ctx, node->redirs, node->redir_cnt) == -1) ? EXIT_ERR : EXIT_OK;
            restore_fds(&saved);
            return rc;
        }
        return EXIT_OK;
    }

    if(bg || strcmp(exp_argv[0], "exit") != 0){
        ctx->exit_warned = 0;
    }

    if(!bg && is_builtin(exp_argv[0])){
        struct SavedFds saved = {NULL, 0};
        fflush(stdout);
        fflush(stderr);
        if(node->redir_cnt > 0){
            if(save_redir_fds(&saved, node->redirs, node->redir_cnt) == -1){
                perror("mysh: fcntl");
                free_exp_argv(exp_argv, exp_argc);
                return EXIT_ERR;
            }
            if(apply_redirs(ctx, node->redirs, node->redir_cnt) == -1){
                restore_fds(&saved);
                free_exp_argv(exp_argv, exp_argc);
                return EXIT_ERR;
            }
        }
        int st = run_builtin(ctx, exp_argc, exp_argv);
        int out_err = (fflush(stdout) == EOF) || ferror(stdout);
        clearerr(stdout);
        fflush(stderr);
        clearerr(stderr);
        if(node->redir_cnt > 0){
            restore_fds(&saved);
        }
        if(out_err && st == EXIT_OK && !ctx->should_exit){
            fprintf(stderr, "mysh: %s: ошибка записи\n", exp_argv[0]);
            free_exp_argv(exp_argv, exp_argc);
            return EXIT_ERR;
        }
        free_exp_argv(exp_argv, exp_argc);
        return st;
    }

    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        free_exp_argv(exp_argv, exp_argc);
        return EXIT_ERR;
    }

    if(pid == 0){
        if((ctx->job_control || bg) && !ctx->is_subshell){
            setpgid(0, 0);
            if(ctx->job_control && !bg) tcsetpgrp(ctx->tty_fd, getpid());
        }
        reset_child_signals();

        if(bg && !ctx->interactive){
            redirect_devnull_stdin();
        }
        if(apply_redirs(ctx, node->redirs, node->redir_cnt) == -1){
            free_exp_argv(exp_argv, exp_argc);
            _exit(EXIT_ERR);
        }
        detach_subshell_tty(ctx);
        if(is_builtin(exp_argv[0])){
            int st = run_builtin(ctx, exp_argc, exp_argv);
            int out_err = (fflush(stdout) == EOF) || ferror(stdout);
            fflush(stderr);
            int code = ctx->should_exit ? ctx->exit_code : ((out_err && st == EXIT_OK) ? EXIT_ERR : st);
            free_exp_argv(exp_argv, exp_argc);
            _exit(code);
        }
        exec_external(exp_argc, exp_argv);
    }

    free_exp_argv(exp_argv, exp_argc);

    if((ctx->job_control || bg) && !ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[JOB_STR_BUF_SZ];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pid);
        return EXIT_OK;
    }

    return jobs_wait_fg(ctx, pid, &pid, 1, cmd_str);
}

static int exec_subshell(struct ShellCtx *ctx, const struct Node *node, int bg){
    ctx->exit_warned = 0;
    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        return EXIT_ERR;
    }

    if(pid == 0){
        if((ctx->job_control || bg) && !ctx->is_subshell){
            setpgid(0, 0);
            if(ctx->job_control && !bg) tcsetpgrp(ctx->tty_fd, getpid());
        }
        reset_child_signals();

        if(bg && !ctx->interactive){
            redirect_devnull_stdin();
        }
        if(apply_redirs(ctx, node->redirs, node->redir_cnt) == -1){
            _exit(EXIT_ERR);
        }
        detach_subshell_tty(ctx);
        int st = exec_node(ctx, node->child, 0);
        fflush(stdout);
        fflush(stderr);
        _exit(ctx->should_exit ? ctx->exit_code : st);
    }

    if((ctx->job_control || bg) && !ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[JOB_STR_BUF_SZ];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pid);
        return EXIT_OK;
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
    ctx->exit_warned = 0;
    int count = node->cmd_cnt;
    if(count <= 0) return EXIT_OK;

    pid_t *pids = (pid_t*)calloc((size_t)count, sizeof(pid_t));
    if(!pids){
        perror("mysh: calloc");
        return EXIT_ERR;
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
                return EXIT_ERR;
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
            return EXIT_ERR;
        }

        if(pid == 0){
            if((ctx->job_control || bg) && !ctx->is_subshell){
                pid_t target_pgid = (pgid == 0) ? getpid() : pgid;
                setpgid(0, target_pgid);
                if(ctx->job_control && !bg) tcsetpgrp(ctx->tty_fd, target_pgid);
            }
            reset_child_signals();

            if(prev_read != -1){
                if(dup2_retry_exec(prev_read, STDIN_FILENO) == -1){
                    perror("mysh: dup2");
                    _exit(EXIT_ERR);
                }
                close(prev_read);
            } else if(bg && !ctx->interactive){
                redirect_devnull_stdin();
            }

            if(pfd[1] != -1){
                close(pfd[0]);
                if(dup2_retry_exec(pfd[1], STDOUT_FILENO) == -1){
                    perror("mysh: dup2");
                    _exit(EXIT_ERR);
                }
                close(pfd[1]);
            }

            detach_subshell_tty(ctx);
            const struct Node *stage = node->cmds[i];

            if(stage->type == NODE_SUBSHELL){
                if(apply_redirs(ctx, stage->redirs, stage->redir_cnt) == -1){
                    _exit(EXIT_ERR);
                }
                int st = exec_node(ctx, stage->child, 0);
                fflush(stdout);
                fflush(stderr);
                _exit(ctx->should_exit ? ctx->exit_code : st);
            } else if(stage->type == NODE_SIMPLE){
                int exp_argc = 0;
                char **exp_argv = NULL;
                expand_argv(ctx, stage, &exp_argc, &exp_argv);
                if(apply_redirs(ctx, stage->redirs, stage->redir_cnt) == -1){
                    free_exp_argv(exp_argv, exp_argc);
                    _exit(EXIT_ERR);
                }
                if(exp_argc == 0){
                    free_exp_argv(exp_argv, exp_argc);
                    _exit(EXIT_OK);
                }
                if(is_builtin(exp_argv[0])){
                    int st = run_builtin(ctx, exp_argc, exp_argv);
                    int out_err = (fflush(stdout) == EOF) || ferror(stdout);
                    fflush(stderr);
                    int code = ctx->should_exit ? ctx->exit_code : ((out_err && st == EXIT_OK) ? EXIT_ERR : st);
                    free_exp_argv(exp_argv, exp_argc);
                    _exit(code);
                }
                exec_external(exp_argc, exp_argv);
            }
            _exit(EXIT_ERR);
        }

        pids[i] = pid;
        spawned++;
        if(pgid == 0) pgid = pid;
        if((ctx->job_control || bg) && !ctx->is_subshell){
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

    char cmd_str[JOB_STR_BUF_SZ];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));

    if(bg){
        int id = jobs_add(pgid, pids, count, JOB_RUNNING, cmd_str);
        report_bg_job(ctx, id, pids[count - 1]);
        free(pids);
        return EXIT_OK;
    }

    int st = jobs_wait_fg(ctx, pgid, pids, count, cmd_str);
    free(pids);
    return st;
}

static int exec_bg_wrapper(struct ShellCtx *ctx, const struct Node *node){
    ctx->exit_warned = 0;
    fflush(NULL);
    pid_t pid = fork();
    if(pid == -1){
        perror("mysh: fork");
        return EXIT_ERR;
    }
    if(pid == 0){
        if(!ctx->is_subshell){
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

    if(!ctx->is_subshell){
        setpgid(pid, pid);
    }

    char cmd_str[JOB_STR_BUF_SZ];
    jobs_format_cmd(node, cmd_str, sizeof(cmd_str));
    int id = jobs_add(pid, &pid, 1, JOB_RUNNING, cmd_str);
    report_bg_job(ctx, id, pid);
    return EXIT_OK;
}

static int exec_and_or(struct ShellCtx *ctx, const struct Node *node, int bg){
    if(bg){
        return exec_bg_wrapper(ctx, node);
    }
    int st = exec_node(ctx, node->left, 0);
    ctx->last_status = st;
    if(ctx->should_exit || ctx->interrupted) return st;

    if(node->op == TOK_AND){
        if(st == EXIT_OK){
            st = exec_node(ctx, node->right, 0);
            ctx->last_status = st;
        }
        return st;
    }
    if(node->op == TOK_OR){
        if(st != EXIT_OK){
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
    return EXIT_ERR;
}