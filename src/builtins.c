#include "builtins.h"
#include "jobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

int is_builtin(const char *name){
    if(!name) return 0;
    if(strcmp(name, "cd") == 0) return 1;
    if(strcmp(name, "pwd") == 0) return 1;
    if(strcmp(name, "exit") == 0) return 1;
    if(strcmp(name, "jobs") == 0) return 1;
    if(strcmp(name, "fg") == 0) return 1;
    if(strcmp(name, "bg") == 0) return 1;
    return 0;
}

static int builtin_cd(const struct Node *node){
    int arg_i = 1;
    if(node->argc > 1 && strcmp(node->argv[1], "--") == 0){
        arg_i = 2;
    }
    if(node->argc - arg_i > 1){
        fprintf(stderr, "mysh: cd: слишком много аргументов\n");
        return 1;
    }

    const char *target = NULL;
    int print_dir = 0;

    if(node->argc - arg_i == 0){
        target = getenv("HOME");
        if(!target || target[0] == '\0'){
            fprintf(stderr, "mysh: cd: переменная HOME не установлена\n");
            return 1;
        }
    } else if(strcmp(node->argv[arg_i], "-") == 0 && arg_i == 1){
        target = getenv("OLDPWD");
        if(!target || target[0] == '\0'){
            fprintf(stderr, "mysh: cd: переменная OLDPWD не установлена\n");
            return 1;
        }
        print_dir = 1;
    } else {
        target = node->argv[arg_i];
    }

    char oldpwd[PATH_MAX];
    int has_old = (getcwd(oldpwd, sizeof(oldpwd)) != NULL);

    if(chdir(target) == -1){
        fprintf(stderr, "mysh: cd: %s: %s\n", target, strerror(errno));
        return 1;
    }

    char newpwd[PATH_MAX];
    if(getcwd(newpwd, sizeof(newpwd)) != NULL){
        if(has_old) setenv("OLDPWD", oldpwd, 1);
        setenv("PWD", newpwd, 1);
        if(print_dir) printf("%s\n", newpwd);
    } else if(print_dir){
        printf("%s\n", target);
    }
    return 0;
}

static int builtin_pwd(void){
    char cwd[PATH_MAX];
    if(getcwd(cwd, sizeof(cwd)) == NULL){
        perror("mysh: pwd");
        return 1;
    }
    printf("%s\n", cwd);
    return 0;
}

static int builtin_exit(struct ShellCtx *ctx, const struct Node *node){
    if(node->argc == 1){
        ctx->should_exit = 1;
        ctx->exit_code = ctx->last_status & 0xFF;
        return ctx->exit_code;
    }

    const char *arg = node->argv[1];
    char *end = NULL;
    errno = 0;
    long val = strtol(arg, &end, 10);

    if(arg[0] == '\0' || *end != '\0'){
        fprintf(stderr, "mysh: exit: %s: требуется числовой аргумент\n", arg);
        ctx->should_exit = 1;
        ctx->exit_code = 2;
        return 2;
    }
    if(errno == ERANGE){
        fprintf(stderr, "mysh: exit: %s: число вне диапазона\n", arg);
        ctx->should_exit = 1;
        ctx->exit_code = 2;
        return 2;
    }
    if(node->argc > 2){
        fprintf(stderr, "mysh: exit: слишком много аргументов\n");
        return 1;
    }

    ctx->should_exit = 1;
    ctx->exit_code = (int)(val & 0xFF);
    return ctx->exit_code;
}

static int parse_job_arg(const struct Node *node, int *out_id){
    *out_id = 0;
    if(node->argc == 1) return 0;
    if(node->argc > 2) return -1;

    const char *s = node->argv[1];
    if(s[0] == '%') s++;
    if(s[0] == '\0') return -1;

    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if(errno == ERANGE || *end != '\0') return -1;
    if(v <= 0 || v > 1000000) return -1;
    *out_id = (int)v;
    return 0;
}

int run_builtin(struct ShellCtx *ctx, const struct Node *node){
    const char *name = node->argv[0];
    if(strcmp(name, "cd") == 0) return builtin_cd(node);
    if(strcmp(name, "pwd") == 0) return builtin_pwd();
    if(strcmp(name, "exit") == 0) return builtin_exit(ctx, node);
    if(strcmp(name, "jobs") == 0){
        jobs_reap(ctx, 1);
        jobs_print();
        return 0;
    }
    if(strcmp(name, "fg") == 0){
        int id = 0;
        if(parse_job_arg(node, &id) == -1){
            fprintf(stderr, "mysh: fg: некорректный номер задачи\n");
            return 1;
        }
        return jobs_fg(ctx, id);
    }
    if(strcmp(name, "bg") == 0){
        int id = 0;
        if(parse_job_arg(node, &id) == -1){
            fprintf(stderr, "mysh: bg: некорректный номер задачи\n");
            return 1;
        }
        return jobs_bg(ctx, id);
    }
    return 1;
}