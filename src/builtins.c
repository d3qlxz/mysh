/* builtins.c - реализация встроенных команд оболочки */
#include "builtins.h"
#include "jobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <signal.h>
#include <limits.h>
#include <errno.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_SIG_NUM       64
#define MAX_JOB_SPEC_ID   1000000
#define EXIT_CODE_MASK    0xFF

struct SigEntry {
    const char *name;
    int num;
};

static const struct SigEntry sig_table[] = {
    {"HUP", SIGHUP},
    {"INT", SIGINT},
    {"QUIT", SIGQUIT},
    {"ILL", SIGILL},
    {"ABRT", SIGABRT},
    {"FPE", SIGFPE},
    {"KILL", SIGKILL},
    {"SEGV", SIGSEGV},
    {"PIPE", SIGPIPE},
    {"ALRM", SIGALRM},
    {"TERM", SIGTERM},
    {"USR1", SIGUSR1},
    {"USR2", SIGUSR2},
    {"CHLD", SIGCHLD},
    {"CONT", SIGCONT},
    {"STOP", SIGSTOP},
    {"TSTP", SIGTSTP},
    {"TTIN", SIGTTIN},
    {"TTOU", SIGTTOU},
    {NULL, 0}
};

static int str_eq_ci(const char *a, const char *b){
    while(*a && *b){
        if(toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int parse_signal_spec(const char *s, int *out_sig){
    if(!s || s[0] == '\0') return -1;
    if(isdigit((unsigned char)s[0])){
        char *end = NULL;
        errno = 0;
        long v = strtol(s, &end, 10);
        if(errno == ERANGE || !end || *end != '\0') return -1;
        if(v < 0 || v > MAX_SIG_NUM) return -1;
        *out_sig = (int)v;
        return 0;
    }
    if((s[0] == 'S' || s[0] == 's') &&
       (s[1] == 'I' || s[1] == 'i') &&
       (s[2] == 'G' || s[2] == 'g')){
        s += 3;
    }
    for(int i = 0; sig_table[i].name != NULL; i++){
        if(str_eq_ci(s, sig_table[i].name)){
            *out_sig = sig_table[i].num;
            return 0;
        }
    }
    return -1;
}

static int parse_job_spec_str(const char *s, int allow_bare, int *out_spec){
    if(!s || s[0] == '\0') return -1;
    if(s[0] == '%'){
        if(s[1] == '\0' || strcmp(s, "%+") == 0 || strcmp(s, "%%") == 0){
            *out_spec = 0;
            return 0;
        }
        if(strcmp(s, "%-") == 0){
            *out_spec = -1;
            return 0;
        }
        s++;
    } else if(!allow_bare){
        return -1;
    }
    if(s[0] == '\0') return -1;
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if(errno == ERANGE || !end || *end != '\0') return -1;
    if(v <= 0 || v > MAX_JOB_SPEC_ID) return -1;
    *out_spec = (int)v;
    return 0;
}

int is_builtin(const char *name){
    if(!name) return 0;
    if(strcmp(name, "cd") == 0) return 1;
    if(strcmp(name, "pwd") == 0) return 1;
    if(strcmp(name, "echo") == 0) return 1;
    if(strcmp(name, "help") == 0) return 1;
    if(strcmp(name, "exit") == 0) return 1;
    if(strcmp(name, "jobs") == 0) return 1;
    if(strcmp(name, "fg") == 0) return 1;
    if(strcmp(name, "bg") == 0) return 1;
    if(strcmp(name, "kill") == 0) return 1;
    if(strcmp(name, "wait") == 0) return 1;
    return 0;
}

static int builtin_cd(int argc, char **argv){
    if(argc > 2){
        fprintf(stderr, "mysh: cd: слишком много аргументов\n");
        return EXIT_ERR;
    }

    const char *target = NULL;
    if(argc == 1){
        target = getenv("HOME");
        if(!target || target[0] == '\0'){
            fprintf(stderr, "mysh: cd: переменная HOME не установлена\n");
            return EXIT_ERR;
        }
    } else if(strcmp(argv[1], "-") == 0){
        fprintf(stderr, "mysh: cd: переход 'cd -' не поддерживается\n");
        return EXIT_ERR;
    } else {
        target = argv[1];
    }

    char oldpwd[PATH_MAX];
    int has_old = (getcwd(oldpwd, sizeof(oldpwd)) != NULL);

    if(chdir(target) == -1){
        fprintf(stderr, "mysh: cd: %s: %s\n", target, strerror(errno));
        return EXIT_ERR;
    }

    char newpwd[PATH_MAX];
    if(getcwd(newpwd, sizeof(newpwd)) != NULL){
        if(has_old) setenv("OLDPWD", oldpwd, 1);
        setenv("PWD", newpwd, 1);
    }
    return EXIT_OK;
}

static int builtin_pwd(int argc, char **argv){
    if(argc > 1){
        fprintf(stderr, "mysh: pwd: опция или аргумент '%s' не поддерживается\n", argv[1]);
        return EXIT_ERR;
    }
    char cwd[PATH_MAX];
    if(getcwd(cwd, sizeof(cwd)) == NULL){
        fprintf(stderr, "mysh: pwd: %s\n", strerror(errno));
        return EXIT_ERR;
    }
    printf("%s\n", cwd);
    return EXIT_OK;
}

static int builtin_echo(int argc, char **argv){
    int newline = 1;
    int i = 1;
    while(i < argc && strcmp(argv[i], "-n") == 0){
        newline = 0;
        i++;
    }
    for(int k = i; k < argc; k++){
        if(k > i) putchar(' ');
        fputs(argv[k], stdout);
    }
    if(newline) putchar('\n');
    return EXIT_OK;
}

static int builtin_help(void){
    puts("mysh — встроенные команды:");
    puts("  cd [каталог]                 смена текущего каталога (без аргументов — $HOME)");
    puts("  pwd                          вывод абсолютного пути текущего каталога");
    puts("  echo [-n] [аргументы...]     вывод аргументов (-n без перевода строки)");
    puts("  help                         вывод этой справки");
    puts("  exit [код]                   завершение работы интерпретатора (0..255)");
    puts("  jobs [-l|-p]                 список активных и остановленных заданий");
    puts("  fg [%n|%+ |%-]               перевод задания на передний план");
    puts("  bg [%n|%+ |%-]               продолжение остановленного задания в фоне");
    puts("  kill [-s СИГ|-СИГ] цель...   отправка сигнала процессу или заданию");
    puts("  wait [pid|%n]...             ожидание завершения заданий или процессов");
    return EXIT_OK;
}

static int builtin_exit(struct ShellCtx *ctx, int argc, char **argv){
    int target_code = ctx->last_status & EXIT_CODE_MASK;

    if(argc >= 2){
        const char *arg = argv[1];
        char *end = NULL;
        errno = 0;
        long val = strtol(arg, &end, 10);

        if(arg[0] == '\0' || *end != '\0'){
            fprintf(stderr, "mysh: exit: %s: требуется числовой аргумент\n", arg);
            ctx->should_exit = 1;
            ctx->exit_code = EXIT_SYNTAX;
            return EXIT_SYNTAX;
        }
        if(errno == ERANGE){
            fprintf(stderr, "mysh: exit: %s: число вне диапазона\n", arg);
            ctx->should_exit = 1;
            ctx->exit_code = EXIT_SYNTAX;
            return EXIT_SYNTAX;
        }
        if(argc > 2){
            fprintf(stderr, "mysh: exit: слишком много аргументов\n");
            return EXIT_ERR;
        }
        target_code = (int)(val & EXIT_CODE_MASK);
    }

    if(ctx->interactive && !ctx->is_subshell){
        jobs_reap(ctx, 1);
        if(jobs_has_stopped_any()){
            if(!ctx->exit_warned){
                fprintf(stderr, "mysh: exit: имеются остановленные задания\n");
                ctx->exit_warned = 1;
                return EXIT_ERR;
            }
            jobs_terminate_stopped();
        }
    }

    ctx->should_exit = 1;
    ctx->exit_code = target_code;
    return target_code;
}

static int builtin_jobs(struct ShellCtx *ctx, int argc, char **argv){
    int mode = 0;
    for(int i = 1; i < argc; i++){
        if(strcmp(argv[i], "-l") == 0) mode = 1;
        else if(strcmp(argv[i], "-p") == 0) mode = 2;
        else {
            fprintf(stderr, "mysh: jobs: неподдерживаемая опция '%s'\n", argv[i]);
            return EXIT_SYNTAX;
        }
    }
    jobs_reap(ctx, 1);
    jobs_print(mode);
    return EXIT_OK;
}

static int builtin_kill(struct ShellCtx *ctx, int argc, char **argv){
    if(argc < 2){
        fprintf(stderr, "mysh: kill: использование: kill [-s SIG | -SIG] <pid | %%job>...\n");
        return EXIT_SYNTAX;
    }

    int i = 1;
    if(strcmp(argv[i], "-l") == 0){
        for(int k = 0; sig_table[k].name != NULL; k++){
            printf("%2d) SIG%s%s", sig_table[k].num, sig_table[k].name,
                   ((k + 1) % 5 == 0 || sig_table[k + 1].name == NULL) ? "\n" : "\t");
        }
        return EXIT_OK;
    }

    int sig = SIGTERM;
    if(argv[i][0] == '-' && argv[i][1] != '\0'){
        if(strcmp(argv[i], "--") == 0){
            i++;
        } else if(strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "-n") == 0){
            if(i + 1 >= argc){
                fprintf(stderr, "mysh: kill: %s требует аргумент\n", argv[i]);
                return EXIT_SYNTAX;
            }
            if(parse_signal_spec(argv[i + 1], &sig) == -1){
                fprintf(stderr, "mysh: kill: неизвестный сигнал '%s'\n", argv[i + 1]);
                return EXIT_ERR;
            }
            i += 2;
            if(i < argc && strcmp(argv[i], "--") == 0) i++;
        } else {
            if(parse_signal_spec(argv[i] + 1, &sig) == -1){
                fprintf(stderr, "mysh: kill: неизвестный сигнал '%s'\n", argv[i] + 1);
                return EXIT_ERR;
            }
            i++;
            if(i < argc && strcmp(argv[i], "--") == 0) i++;
        }
    }

    if(i >= argc){
        fprintf(stderr, "mysh: kill: не указан процесс или задача\n");
        return EXIT_SYNTAX;
    }

    int rc = EXIT_OK;
    for(; i < argc; i++){
        if(argv[i][0] == '%'){
            int spec = 0;
            if(parse_job_spec_str(argv[i], 0, &spec) == -1){
                fprintf(stderr, "mysh: kill: некорректный номер задачи '%s'\n", argv[i]);
                rc = EXIT_ERR;
                continue;
            }
            if(jobs_kill_spec(ctx, spec, sig) != 0) rc = EXIT_ERR;
        } else {
            char *end = NULL;
            errno = 0;
            long pid_v = strtol(argv[i], &end, 10);
            if(errno == ERANGE || argv[i][0] == '\0' || !end || *end != '\0'){
                fprintf(stderr, "mysh: kill: некорректный PID '%s'\n", argv[i]);
                rc = EXIT_ERR;
                continue;
            }
            if(jobs_kill_pid(ctx, (pid_t)pid_v, sig) != 0) rc = EXIT_ERR;
        }
    }
    return rc;
}

static int builtin_wait(struct ShellCtx *ctx, int argc, char **argv){
    if(argc == 1){
        return jobs_wait_all(ctx);
    }

    int last_rc = EXIT_OK;
    for(int i = 1; i < argc; i++){
        if(argv[i][0] == '%'){
            int spec = 0;
            if(parse_job_spec_str(argv[i], 0, &spec) == -1){
                fprintf(stderr, "mysh: wait: некорректный номер задачи '%s'\n", argv[i]);
                last_rc = EXIT_NOT_FOUND;
                continue;
            }
            last_rc = jobs_wait_spec(ctx, spec);
        } else {
            char *end = NULL;
            errno = 0;
            long pid_v = strtol(argv[i], &end, 10);
            if(errno == ERANGE || argv[i][0] == '\0' || !end || *end != '\0' || pid_v <= 0){
                fprintf(stderr, "mysh: wait: некорректный PID '%s'\n", argv[i]);
                last_rc = EXIT_NOT_FOUND;
                continue;
            }
            last_rc = jobs_wait_pid(ctx, (pid_t)pid_v);
        }
        if(ctx->interrupted) break;
    }
    return last_rc;
}

int run_builtin(struct ShellCtx *ctx, int argc, char **argv){
    if(argc <= 0 || !argv || !argv[0]) return EXIT_OK;
    const char *name = argv[0];
    if(strcmp(name, "cd") == 0) return builtin_cd(argc, argv);
    if(strcmp(name, "pwd") == 0) return builtin_pwd(argc, argv);
    if(strcmp(name, "echo") == 0) return builtin_echo(argc, argv);
    if(strcmp(name, "help") == 0) return builtin_help();
    if(strcmp(name, "exit") == 0) return builtin_exit(ctx, argc, argv);
    if(strcmp(name, "jobs") == 0) return builtin_jobs(ctx, argc, argv);
    if(strcmp(name, "kill") == 0) return builtin_kill(ctx, argc, argv);
    if(strcmp(name, "wait") == 0) return builtin_wait(ctx, argc, argv);
    if(strcmp(name, "fg") == 0){
        int spec = 0;
        if(argc > 2){
            fprintf(stderr, "mysh: fg: слишком много аргументов\n");
            return EXIT_ERR;
        }
        if(argc == 2 && parse_job_spec_str(argv[1], 1, &spec) == -1){
            fprintf(stderr, "mysh: fg: некорректный номер задачи\n");
            return EXIT_ERR;
        }
        return jobs_fg(ctx, spec);
    }
    if(strcmp(name, "bg") == 0){
        int spec = 0;
        if(argc > 2){
            fprintf(stderr, "mysh: bg: слишком много аргументов\n");
            return EXIT_ERR;
        }
        if(argc == 2 && parse_job_spec_str(argv[1], 1, &spec) == -1){
            fprintf(stderr, "mysh: bg: некорректный номер задачи\n");
            return EXIT_ERR;
        }
        return jobs_bg(ctx, spec);
    }
    return EXIT_ERR;
}