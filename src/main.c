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

static void init_shell_terminal(struct ShellCtx *ctx){
    if(!ctx->interactive) return;
    int dup_tty = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 10);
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

static int process_line(struct ShellCtx *ctx, const char *line, int dump_tok, int dump_tree){
    struct TokenList tl;
    if(tokenize(line, &tl) == -1){
        ctx->last_status = 2;
        if(!ctx->interactive){
            ctx->should_exit = 1;
            ctx->exit_code = 2;
        }
        return 2;
    }

    if(dump_tok){
        dump_tokens(&tl);
        free_tokens(&tl);
        ctx->last_status = 0;
        return 0;
    }

    int syn_err = 0;
    struct Node *ast = parse_tokens(&tl, &syn_err);

    if(syn_err){
        free_tokens(&tl);
        ctx->last_status = 2;
        if(!ctx->interactive){
            ctx->should_exit = 1;
            ctx->exit_code = 2;
        }
        return 2;
    }

    if(!ast){
        free_tokens(&tl);
        return ctx->last_status;
    }

    if(dump_tree){
        dump_ast(ast, 0);
        free_ast(ast);
        free_tokens(&tl);
        ctx->last_status = 0;
        return 0;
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
                return 2;
            }
            has_c = 1;
            cmd_str = argv[++i];
        } else {
            fprintf(stderr, "mysh: %s: неподдерживаемый аргумент запуска\n", argv[i]);
            return 2;
        }
    }

    if(dump_tok && dump_tree){
        fprintf(stderr, "mysh: flags: нельзя одновременно указывать --dump-tokens и --dump-ast\n");
        return 2;
    }

    struct ShellCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.tty_fd = -1;
    ctx.interactive = isatty(STDIN_FILENO) && !has_c && !dump_tok && !dump_tree;

    jobs_init();
    init_shell_terminal(&ctx);

    if(has_c){
        int ret = process_line(&ctx, cmd_str, dump_tok, dump_tree);
        jobs_cleanup();
        if(ctx.tty_fd > STDERR_FILENO) close(ctx.tty_fd);
        return ctx.should_exit ? ctx.exit_code : ret;
    }

    char buf[4096];
    while(!ctx.should_exit){
        jobs_reap(&ctx, 1);
        int len = read_command_line(buf, (int)sizeof(buf), ctx.interactive, "mysh> ");
        if(len == -2){
            ctx.last_status = 2;
            if(!ctx.interactive){
                ctx.exit_code = 2;
                ctx.should_exit = 1;
                break;
            }
            continue;
        }
        if(len == -1) break;
        if(len == 0) continue;
        process_line(&ctx, buf, dump_tok, dump_tree);
    }

    int final_code = ctx.should_exit ? ctx.exit_code : ctx.last_status;
    jobs_cleanup();
    if(ctx.tty_fd > STDERR_FILENO) close(ctx.tty_fd);
    return final_code;
}