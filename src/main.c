/* main.c - точка входа, разбор аргументов и главный цикл */
#include "shell.h"
#include "term.h"
#include "lexer.h"
#include "parser.h"
#include "jobs.h"
#include "exec.h"
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#define HD_INIT_CAP 64

static void init_shell_terminal(struct ShellCtx *ctx){
    if(!ctx->interactive) return;
    int dup_tty = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, TTY_DUP_MIN_FD);
    ctx->tty_fd = (dup_tty != -1) ? dup_tty : STDIN_FILENO;

    pid_t fg_pgid;
    while((fg_pgid = tcgetpgrp(ctx->tty_fd)) != -1 && fg_pgid != (ctx->shell_pgid = getpgrp())){
        kill(-ctx->shell_pgid, SIGTTIN);
    }

    init_terminal_signals(1);

    if(fg_pgid == -1){
        ctx->job_control = 0;
        ctx->shell_pgid = getpgrp();
        return;
    }

    pid_t self = getpid();
    if(setpgid(self, self) == 0){
        ctx->shell_pgid = self;
    } else {
        ctx->shell_pgid = getpgrp();
    }

    if(tcsetpgrp(ctx->tty_fd, ctx->shell_pgid) == 0){
        ctx->job_control = 1;
    } else {
        ctx->job_control = 0;
    }
}

static int read_single_heredoc(struct ShellCtx *ctx, struct Redir *r, int allow_stdin){
    char delim[512];
    format_unmarked(r->file, delim, (int)sizeof(delim));
    int strip_tabs = (r->type == R_HEREDOC_STRIP);

    if(!allow_stdin){
        fprintf(stderr, "mysh: warning: here-document delimited by end-of-file (wanted '%s')\n", delim);
        r->body = (char*)calloc(1, 1);
        return 0;
    }

    size_t cap = HD_INIT_CAP;
    size_t len = 0;
    char *body = (char*)malloc(cap);
    if(!body){
        perror("mysh: malloc");
        exit(EXIT_ERR);
    }
    body[0] = '\0';

    char line[LINE_MAX_LEN];
    while(1){
        int n = read_heredoc_line(line, (int)sizeof(line), ctx->interactive, "> ");
        if(n == -2){
            free(body);
            ctx->last_status = EXIT_SIG_BASE + SIGINT;
            return -2;
        }
        if(n == -1){
            fprintf(stderr, "mysh: warning: here-document delimited by end-of-file (wanted '%s')\n", delim);
            break;
        }
        const char *p = line;
        if(strip_tabs){
            while(*p == '\t') p++;
        }
        if(strcmp(p, delim) == 0){
            break;
        }
        size_t plen = strlen(p);
        while(len + plen + 2 > cap){
            cap *= 2;
            body = (char*)realloc(body, cap);
            if(!body){
                perror("mysh: realloc");
                exit(EXIT_ERR);
            }
        }
        memcpy(body + len, p, plen);
        len += plen;
        body[len++] = '\n';
        body[len] = '\0';
    }
    r->body = body;
    return 0;
}

static int collect_heredocs(struct ShellCtx *ctx, struct Node *n, int allow_stdin){
    if(!n) return 0;

    if(n->type == NODE_SIMPLE || n->type == NODE_SUBSHELL){
        if(n->type == NODE_SUBSHELL){
            int rc = collect_heredocs(ctx, n->child, allow_stdin);
            if(rc != 0) return rc;
        }
        for(int i = 0; i < n->redir_cnt; i++){
            struct Redir *r = &n->redirs[i];
            if((r->type == R_HEREDOC || r->type == R_HEREDOC_STRIP) && r->body == NULL){
                int rc = read_single_heredoc(ctx, r, allow_stdin);
                if(rc != 0) return rc;
            }
        }
    } else if(n->type == NODE_PIPE){
        for(int i = 0; i < n->cmd_cnt; i++){
            int rc = collect_heredocs(ctx, n->cmds[i], allow_stdin);
            if(rc != 0) return rc;
        }
    } else if(n->type == NODE_AND_OR){
        int rc = collect_heredocs(ctx, n->left, allow_stdin);
        if(rc != 0) return rc;
        return collect_heredocs(ctx, n->right, allow_stdin);
    } else if(n->type == NODE_LIST){
        for(int i = 0; i < n->item_cnt; i++){
            int rc = collect_heredocs(ctx, n->items[i].cmd, allow_stdin);
            if(rc != 0) return rc;
        }
    }
    return 0;
}

static int process_line(struct ShellCtx *ctx, const char *line, int dump_tok, int dump_tree, int allow_stdin){
    struct TokenList tl;
    if(tokenize(line, &tl) == -1){
        ctx->exit_warned = 0;
        ctx->last_status = EXIT_SYNTAX;
        if(!ctx->interactive){
            ctx->should_exit = 1;
            ctx->exit_code = EXIT_SYNTAX;
        }
        return EXIT_SYNTAX;
    }

    if(dump_tok){
        dump_tokens(&tl);
        free_tokens(&tl);
        ctx->last_status = EXIT_OK;
        return EXIT_OK;
    }

    int syn_err = 0;
    struct Node *ast = parse_tokens(&tl, &syn_err);

    if(syn_err){
        ctx->exit_warned = 0;
        free_tokens(&tl);
        ctx->last_status = EXIT_SYNTAX;
        if(!ctx->interactive){
            ctx->should_exit = 1;
            ctx->exit_code = EXIT_SYNTAX;
        }
        return EXIT_SYNTAX;
    }

    if(!ast){
        free_tokens(&tl);
        return ctx->last_status;
    }

    if(dump_tree){
        dump_ast(ast, 0);
        free_ast(ast);
        free_tokens(&tl);
        ctx->last_status = EXIT_OK;
        return EXIT_OK;
    }

    if(collect_heredocs(ctx, ast, allow_stdin) != 0){
        ctx->exit_warned = 0;
        free_ast(ast);
        free_tokens(&tl);
        return ctx->last_status;
    }

    ctx->interrupted = 0;
    int st = exec_node(ctx, ast, 0);
    ctx->last_status = st;

    free_ast(ast);
    free_tokens(&tl);
    return st;
}

int main(int argc, char *argv[]){
    int dump_tok = 0;
    int dump_tree = 0;
    int has_c = 0;
    const char *cmd_str = NULL;

    for(int i = 1; i < argc; i++){
        if(strcmp(argv[i], "--dump-tokens") == 0){
            dump_tok = 1;
        } else if(strcmp(argv[i], "--dump-ast") == 0){
            dump_tree = 1;
        } else if(strcmp(argv[i], "-c") == 0){
            if(has_c || i + 1 >= argc){
                fprintf(stderr, "mysh: -c: неверные аргументы опции\n");
                return EXIT_SYNTAX;
            }
            has_c = 1;
            cmd_str = argv[++i];
        } else {
            fprintf(stderr, "mysh: %s: неподдерживаемый аргумент запуска\n", argv[i]);
            return EXIT_SYNTAX;
        }
    }

    if(dump_tok && dump_tree){
        fprintf(stderr, "mysh: flags: нельзя одновременно указывать --dump-tokens и --dump-ast\n");
        return EXIT_SYNTAX;
    }

    struct ShellCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.tty_fd = -1;
    ctx.root_pid = getpid();
    ctx.interactive = isatty(STDIN_FILENO) && !has_c && !dump_tok && !dump_tree;

    history_init(&ctx.hist);
    jobs_init();
    init_shell_terminal(&ctx);

    if(has_c){
        int ret = process_line(&ctx, cmd_str, dump_tok, dump_tree, 0);
        jobs_cleanup();
        history_free(&ctx.hist);
        if(ctx.tty_fd > STDERR_FILENO) close(ctx.tty_fd);
        return ctx.should_exit ? ctx.exit_code : ret;
    }

    char buf[LINE_MAX_LEN];
    while(!ctx.should_exit){
        jobs_reap(&ctx, ctx.interactive);
        int len = read_command_line(&ctx.hist, buf, (int)sizeof(buf), ctx.interactive, "mysh> ");
        if(len == -2){
            ctx.exit_warned = 0;
            ctx.last_status = EXIT_SYNTAX;
            if(!ctx.interactive){
                ctx.exit_code = EXIT_SYNTAX;
                ctx.should_exit = 1;
                break;
            }
            continue;
        }
        if(len == -1) break;
        if(len == 0) continue;
        process_line(&ctx, buf, dump_tok, dump_tree, 1);
    }

    if(!ctx.should_exit && ctx.interactive && jobs_has_stopped_any()){
        jobs_terminate_stopped();
    }

    int final_code = ctx.should_exit ? ctx.exit_code : ctx.last_status;
    jobs_cleanup();
    history_free(&ctx.hist);
    if(ctx.tty_fd > STDERR_FILENO) close(ctx.tty_fd);
    return final_code;
}