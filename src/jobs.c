/* jobs.c - управление заданиями, группами процессов и сигналами */
#include "jobs.h"
#include "lexer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <errno.h>

#define MAX_JOBS          64
#define JOB_CMD_MAX       256
#define SYNC_POLL_STEPS   60
#define SYNC_FAST_STEPS   20
#define SYNC_FAST_MS      1
#define SYNC_SLOW_MS      5

struct Job {
    int used;
    int id;
    unsigned long order;
    pid_t pgid;
    pid_t *pids;
    int *done;
    int *stopped;
    int count;
    int last_status;
    int last_signaled;
    enum JobState state;
    char cmd[JOB_CMD_MAX];
};

static struct Job jobs[MAX_JOBS];
static int next_job_id = 1;
static unsigned long next_job_order = 1;
static volatile sig_atomic_t wait_interrupted = 0;

static void wait_sigint_handler(int sig){
    (void)sig;
    int saved = errno;
    wait_interrupted = 1;
    errno = saved;
}

static void sleep_ms(int ms){
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while(nanosleep(&ts, &ts) == -1 && errno == EINTR){
    }
}

static int decode_wait_status(int st){
    if(WIFEXITED(st)) return WEXITSTATUS(st);
    if(WIFSIGNALED(st)) return EXIT_SIG_BASE + WTERMSIG(st);
    if(WIFSTOPPED(st)) return EXIT_SIG_BASE + WSTOPSIG(st);
    return EXIT_ERR;
}

static int is_stop_signal(int sig){
    if(sig == SIGTSTP || sig == SIGSTOP) return 1;
    if(sig == SIGTTIN || sig == SIGTTOU) return 1;
    return 0;
}

static int is_term_signal(int sig){
    if(sig == SIGTERM || sig == SIGKILL) return 1;
    if(sig == SIGINT || sig == SIGHUP) return 1;
    if(sig == SIGQUIT || sig == SIGABRT) return 1;
    return 0;
}

static void append_str(char *buf, size_t sz, size_t *off, const char *s){
    if(!s || *off + 1 >= sz) return;
    size_t len = strlen(s);
    size_t avail = sz - 1 - *off;
    if(len > avail) len = avail;
    memcpy(buf + *off, s, len);
    *off += len;
    buf[*off] = '\0';
}

static void format_rec(const struct Node *n, char *buf, size_t sz, size_t *off){
    if(!n || *off + 1 >= sz) return;
    if(n->type == NODE_SIMPLE){
        for(int i = 0; i < n->argc; i++){
            if(i > 0) append_str(buf, sz, off, " ");
            char plain[256];
            format_unmarked(n->argv[i], plain, (int)sizeof(plain));
            append_str(buf, sz, off, plain);
        }
    } else if(n->type == NODE_SUBSHELL){
        append_str(buf, sz, off, "(");
        format_rec(n->child, buf, sz, off);
        append_str(buf, sz, off, ")");
    } else if(n->type == NODE_PIPE){
        for(int i = 0; i < n->cmd_cnt; i++){
            if(i > 0) append_str(buf, sz, off, " | ");
            format_rec(n->cmds[i], buf, sz, off);
        }
    } else if(n->type == NODE_AND_OR){
        format_rec(n->left, buf, sz, off);
        append_str(buf, sz, off, n->op == TOK_AND ? " && " : " || ");
        format_rec(n->right, buf, sz, off);
    } else if(n->type == NODE_LIST){
        for(int i = 0; i < n->item_cnt; i++){
            if(i > 0) append_str(buf, sz, off, " ");
            format_rec(n->items[i].cmd, buf, sz, off);
            if(n->items[i].bg) append_str(buf, sz, off, " &");
            else if(i + 1 < n->item_cnt) append_str(buf, sz, off, ";");
        }
    }
}

void jobs_format_cmd(const struct Node *n, char *buf, size_t sz){
    if(!buf || sz == 0) return;
    buf[0] = '\0';
    size_t off = 0;
    format_rec(n, buf, sz, &off);
}

void jobs_init(void){
    memset(jobs, 0, sizeof(jobs));
    next_job_id = 1;
    next_job_order = 1;
}

static void job_free_slot(struct Job *j){
    free(j->pids);
    free(j->done);
    free(j->stopped);
    memset(j, 0, sizeof(*j));
}

void jobs_cleanup(void){
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used){
            job_free_slot(&jobs[i]);
        }
    }
    next_job_id = 1;
    next_job_order = 1;
}

static void update_next_id(void){
    int max_id = 0;
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used && jobs[i].id > max_id){
            max_id = jobs[i].id;
        }
    }
    next_job_id = max_id + 1;
}

static int job_rank_better(const struct Job *a, const struct Job *b){
    if(!b) return 1;
    int a_stop = (a->state == JOB_STOPPED) ? 1 : 0;
    int b_stop = (b->state == JOB_STOPPED) ? 1 : 0;
    if(a_stop != b_stop) return a_stop > b_stop;
    return a->order > b->order;
}

static void compute_cur_prev(int *cur_id, int *prev_id){
    const struct Job *first = NULL;
    const struct Job *second = NULL;

    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used) continue;
        if(job_rank_better(&jobs[i], first)){
            second = first;
            first = &jobs[i];
        } else if(job_rank_better(&jobs[i], second)){
            second = &jobs[i];
        }
    }
    if(cur_id) *cur_id = first ? first->id : 0;
    if(prev_id) *prev_id = second ? second->id : 0;
}

static char job_marker(int id){
    int cur_id = 0, prev_id = 0;
    compute_cur_prev(&cur_id, &prev_id);
    if(id == cur_id) return '+';
    if(id == prev_id) return '-';
    return ' ';
}

static int all_done(const int *done, int count){
    for(int i = 0; i < count; i++){
        if(!done[i]) return 0;
    }
    return 1;
}

static int all_done_or_stopped(const int *done, const int *stopped, int count){
    for(int i = 0; i < count; i++){
        if(!done[i] && !stopped[i]) return 0;
    }
    return 1;
}

static int job_has_stopped(const struct Job *j){
    for(int i = 0; i < j->count; i++){
        if(!j->done[i] && j->stopped[i]) return 1;
    }
    return 0;
}

int jobs_has_stopped_any(void){
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used && (jobs[i].state == JOB_STOPPED || job_has_stopped(&jobs[i]))){
            return 1;
        }
    }
    return 0;
}

void jobs_terminate_stopped(void){
    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used) continue;
        if(jobs[i].state == JOB_STOPPED || job_has_stopped(&jobs[i])){
            if(kill(-jobs[i].pgid, SIGHUP) == -1 && errno == ESRCH){
                for(int k = 0; k < jobs[i].count; k++){
                    if(!jobs[i].done[k]){
                        kill(jobs[i].pids[k], SIGHUP);
                        kill(jobs[i].pids[k], SIGCONT);
                    }
                }
            } else {
                kill(-jobs[i].pgid, SIGCONT);
            }
        }
    }
}

static struct Job* find_job_by_id_exact(int id){
    if(id <= 0) return NULL;
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used && jobs[i].id == id) return &jobs[i];
    }
    return NULL;
}

static struct Job* find_job_by_spec(int spec){
    if(spec == 0){
        int cur_id = 0;
        compute_cur_prev(&cur_id, NULL);
        return find_job_by_id_exact(cur_id);
    }
    if(spec == -1){
        int prev_id = 0;
        compute_cur_prev(NULL, &prev_id);
        return find_job_by_id_exact(prev_id);
    }
    return find_job_by_id_exact(spec);
}

static struct Job* find_job_by_pid(pid_t pid, int *proc_idx){
    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used) continue;
        for(int k = 0; k < jobs[i].count; k++){
            if(jobs[i].pids[k] == pid){
                if(proc_idx) *proc_idx = k;
                return &jobs[i];
            }
        }
    }
    return NULL;
}

static int jobs_add_internal(pid_t pgid, const pid_t *pids, const int *done, const int *stopped,
                             int count, int last_status, enum JobState state, const char *cmd){
    if(count <= 0) return -1;
    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used){
            jobs[i].pids = (pid_t*)calloc((size_t)count, sizeof(pid_t));
            jobs[i].done = (int*)calloc((size_t)count, sizeof(int));
            jobs[i].stopped = (int*)calloc((size_t)count, sizeof(int));
            if(!jobs[i].pids || !jobs[i].done || !jobs[i].stopped){
                job_free_slot(&jobs[i]);
                return -1;
            }
            jobs[i].used = 1;
            jobs[i].id = next_job_id++;
            jobs[i].order = next_job_order++;
            jobs[i].pgid = pgid;
            jobs[i].count = count;
            jobs[i].state = state;
            jobs[i].last_status = last_status;
            jobs[i].last_signaled = 0;
            memcpy(jobs[i].pids, pids, sizeof(pid_t) * (size_t)count);
            if(done){
                memcpy(jobs[i].done, done, sizeof(int) * (size_t)count);
            }
            if(stopped){
                memcpy(jobs[i].stopped, stopped, sizeof(int) * (size_t)count);
            }
            snprintf(jobs[i].cmd, sizeof(jobs[i].cmd), "%s", cmd ? cmd : "");
            return jobs[i].id;
        }
    }
    return -1;
}

int jobs_add(pid_t pgid, const pid_t *pids, int count, enum JobState state, const char *cmd){
    return jobs_add_internal(pgid, pids, NULL, NULL, count, 0, state, cmd);
}

static void handle_wait_event(struct ShellCtx *ctx, pid_t pid, int st, int notify){
    int idx = -1;
    struct Job *j = find_job_by_pid(pid, &idx);
    if(!j) return;

    if(WIFSTOPPED(st)){
        j->stopped[idx] = 1;
        if(j->state != JOB_STOPPED && all_done_or_stopped(j->done, j->stopped, j->count)){
            j->state = JOB_STOPPED;
            j->order = next_job_order++;
            if(notify && ctx && ctx->interactive){
                printf("[%d]%c  %-24s%s\n", j->id, job_marker(j->id), "Stopped", j->cmd);
            }
        }
    } else if(WIFCONTINUED(st)){
        j->stopped[idx] = 0;
        if(j->state != JOB_RUNNING){
            j->state = JOB_RUNNING;
        }
    } else if(WIFEXITED(st) || WIFSIGNALED(st)){
        j->done[idx] = 1;
        j->stopped[idx] = 0;
        if(idx == j->count - 1){
            j->last_status = decode_wait_status(st);
            j->last_signaled = WIFSIGNALED(st) ? 1 : 0;
        }
        if(all_done(j->done, j->count)){
            if(notify && ctx && ctx->interactive){
                const char *label = j->last_signaled ? "Terminated" : "Done";
                printf("[%d]%c  %-24s%s\n", j->id, job_marker(j->id), label, j->cmd);
            }
            job_free_slot(j);
            update_next_id();
        } else if(j->state != JOB_STOPPED && all_done_or_stopped(j->done, j->stopped, j->count)){
            j->state = JOB_STOPPED;
            j->order = next_job_order++;
            if(notify && ctx && ctx->interactive){
                printf("[%d]%c  %-24s%s\n", j->id, job_marker(j->id), "Stopped", j->cmd);
            }
        }
    }
}

void jobs_reap(struct ShellCtx *ctx, int notify){
    int st = 0;
    pid_t pid;
    while(1){
        pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED);
        if(pid > 0){
            handle_wait_event(ctx, pid, st, notify);
        } else if(pid == -1 && errno == EINTR){
            continue;
        } else {
            break;
        }
    }
}

void jobs_print(int mode){
    int cur_id = 0, prev_id = 0;
    compute_cur_prev(&cur_id, &prev_id);

    int order[MAX_JOBS];
    int cnt = 0;
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used) order[cnt++] = i;
    }
    for(int i = 0; i < cnt; i++){
        for(int k = i + 1; k < cnt; k++){
            if(jobs[order[k]].id < jobs[order[i]].id){
                int tmp = order[i];
                order[i] = order[k];
                order[k] = tmp;
            }
        }
    }

    for(int idx = 0; idx < cnt; idx++){
        struct Job *j = &jobs[order[idx]];
        if(mode == 2){
            printf("%d\n", (int)j->pgid);
            continue;
        }
        char mark = ' ';
        if(j->id == cur_id) mark = '+';
        else if(j->id == prev_id) mark = '-';
        const char *st = (j->state == JOB_STOPPED) ? "Stopped" : "Running";
        const char *suf = (j->state == JOB_RUNNING) ? " &" : "";
        if(mode == 1){
            printf("[%d]%c %d %-24s%s%s\n", j->id, mark, (int)j->pgid, st, j->cmd, suf);
        } else {
            printf("[%d]%c  %-24s%s%s\n", j->id, mark, st, j->cmd, suf);
        }
    }
}

static int wait_group_fg(struct ShellCtx *ctx, pid_t pgid, const pid_t *pids,
                         int *done, int *stopped, int count, int *last_st_io, int *was_stopped){
    *was_stopped = 0;
    int saw_stop = 0;
    int stop_st = 0;
    int sigint_killed = 0;

    if(ctx->job_control && !ctx->is_subshell){
        tcsetpgrp(ctx->tty_fd, pgid);
        while(!all_done_or_stopped(done, stopped, count)){
            int st = 0;
            pid_t w = waitpid(-pgid, &st, WUNTRACED);
            if(w == -1){
                if(errno == EINTR) continue;
                break;
            }
            for(int i = 0; i < count; i++){
                if(pids[i] != w) continue;
                if(WIFSTOPPED(st)){
                    stopped[i] = 1;
                    stop_st = decode_wait_status(st);
                    saw_stop = 1;
                } else if(WIFEXITED(st) || WIFSIGNALED(st)){
                    done[i] = 1;
                    stopped[i] = 0;
                    if(i == count - 1){
                        *last_st_io = decode_wait_status(st);
                    }
                    if(WIFSIGNALED(st) && WTERMSIG(st) == SIGINT){
                        sigint_killed = 1;
                    }
                }
                break;
            }
        }
        tcsetpgrp(ctx->tty_fd, ctx->shell_pgid);
        if(saw_stop && !all_done(done, count)){
            *was_stopped = 1;
        }
    } else {
        for(int i = 0; i < count; i++){
            if(done[i]) continue;
            int st = 0;
            pid_t w;
            while((w = waitpid(pids[i], &st, 0)) == -1 && errno == EINTR){
            }
            if(w > 0){
                done[i] = 1;
                stopped[i] = 0;
                if(i == count - 1){
                    *last_st_io = decode_wait_status(st);
                }
                if(WIFSIGNALED(st) && WTERMSIG(st) == SIGINT){
                    sigint_killed = 1;
                }
            }
        }
    }

    if(!(*was_stopped) && sigint_killed){
        ctx->interrupted = 1;
        if(ctx->interactive && !ctx->is_subshell){
            ssize_t r = write(STDOUT_FILENO, "\n", 1);
            (void)r;
        }
    }
    return (*was_stopped) ? stop_st : *last_st_io;
}

int jobs_wait_fg(struct ShellCtx *ctx, pid_t pgid, const pid_t *pids, int count, const char *cmd){
    if(count <= 0) return 0;
    int *done = (int*)calloc((size_t)count, sizeof(int));
    int *stopped = (int*)calloc((size_t)count, sizeof(int));
    if(!done || !stopped){
        free(done);
        free(stopped);
        perror("mysh: calloc");
        exit(EXIT_ERR);
    }
    int last_st = 0;
    int was_stopped = 0;
    int ret = wait_group_fg(ctx, pgid, pids, done, stopped, count, &last_st, &was_stopped);
    if(was_stopped){
        int id = jobs_add_internal(pgid, pids, done, stopped, count, last_st, JOB_STOPPED, cmd);
        if(ctx->interactive && !ctx->is_subshell){
            if(id > 0){
                printf("\n[%d]%c  %-24s%s\n", id, job_marker(id), "Stopped", cmd ? cmd : "");
            } else {
                fprintf(stderr, "\nmysh: jobs: таблица задач переполнена (pgid %d)\n", (int)pgid);
            }
        }
    }
    free(done);
    free(stopped);
    return ret;
}

int jobs_fg(struct ShellCtx *ctx, int job_spec){
    if(!ctx->job_control || ctx->is_subshell){
        fprintf(stderr, "mysh: fg: управление задачами недоступно\n");
        return EXIT_ERR;
    }
    jobs_reap(ctx, 1);
    struct Job *j = find_job_by_spec(job_spec);
    if(!j){
        fprintf(stderr, "mysh: fg: задача не найдена\n");
        return EXIT_ERR;
    }
    printf("%s\n", j->cmd);
    fflush(stdout);

    tcsetpgrp(ctx->tty_fd, j->pgid);
    if(kill(-j->pgid, SIGCONT) == -1 && errno != ESRCH){
        tcsetpgrp(ctx->tty_fd, ctx->shell_pgid);
        perror("mysh: fg: kill");
        return EXIT_ERR;
    }
    for(int i = 0; i < j->count; i++){
        j->stopped[i] = 0;
    }
    j->state = JOB_RUNNING;
    j->order = next_job_order++;

    int was_stopped = 0;
    int ret = wait_group_fg(ctx, j->pgid, j->pids, j->done, j->stopped, j->count, &j->last_status, &was_stopped);
    if(was_stopped){
        j->state = JOB_STOPPED;
        j->order = next_job_order++;
        printf("\n[%d]%c  %-24s%s\n", j->id, job_marker(j->id), "Stopped", j->cmd);
    } else {
        job_free_slot(j);
        update_next_id();
    }
    return ret;
}

int jobs_bg(struct ShellCtx *ctx, int job_spec){
    if(!ctx->job_control || ctx->is_subshell){
        fprintf(stderr, "mysh: bg: управление задачами недоступно\n");
        return EXIT_ERR;
    }
    jobs_reap(ctx, 1);
    struct Job *j = find_job_by_spec(job_spec);
    if(!j){
        fprintf(stderr, "mysh: bg: задача не найдена\n");
        return EXIT_ERR;
    }

    int job_id = j->id;
    int had_stopped = job_has_stopped(j);
    if(kill(-j->pgid, SIGCONT) == -1 && errno != ESRCH){
        perror("mysh: bg: kill");
        return EXIT_ERR;
    }
    if(had_stopped){
        for(int step = 0; step < SYNC_POLL_STEPS; step++){
            jobs_reap(ctx, 0);
            j = find_job_by_id_exact(job_id);
            if(!j || !job_has_stopped(j)) break;
            sleep_ms(step < SYNC_FAST_STEPS ? SYNC_FAST_MS : SYNC_SLOW_MS);
        }
    }
    j = find_job_by_id_exact(job_id);
    if(j){
        for(int i = 0; i < j->count; i++){
            j->stopped[i] = 0;
        }
        j->state = JOB_RUNNING;
        j->order = next_job_order++;
        printf("[%d]%c %s &\n", j->id, job_marker(j->id), j->cmd);
    }
    return EXIT_OK;
}

static int send_signal_to_job(const struct Job *j, int sig){
    if(kill(-j->pgid, sig) == 0) return 0;
    if(errno != ESRCH) return -1;

    int sent_any = 0;
    int last_err = ESRCH;
    for(int i = 0; i < j->count; i++){
        if(j->done[i]) continue;
        if(kill(j->pids[i], sig) == 0){
            sent_any = 1;
        } else {
            last_err = errno;
        }
    }
    if(sent_any) return 0;
    errno = last_err;
    return -1;
}

int jobs_kill_spec(struct ShellCtx *ctx, int job_spec, int sig){
    jobs_reap(ctx, 0);
    struct Job *j = find_job_by_spec(job_spec);
    if(!j){
        fprintf(stderr, "mysh: kill: задача не найдена\n");
        return EXIT_ERR;
    }

    int job_id = j->id;
    int had_stopped = job_has_stopped(j);

    if(send_signal_to_job(j, sig) == -1 && errno != ESRCH){
        perror("mysh: kill");
        return EXIT_ERR;
    }
    if(is_term_signal(sig) && sig != SIGKILL && had_stopped){
        send_signal_to_job(j, SIGCONT);
    }

    if(sig != 0){
        for(int step = 0; step < SYNC_POLL_STEPS; step++){
            jobs_reap(ctx, 0);
            j = find_job_by_id_exact(job_id);
            if(!j) break;
            if(is_stop_signal(sig) && j->state == JOB_STOPPED) break;
            if(sig == SIGCONT && !job_has_stopped(j)) break;
            if(!is_stop_signal(sig) && sig != SIGCONT && !is_term_signal(sig)) break;
            sleep_ms(step < SYNC_FAST_STEPS ? SYNC_FAST_MS : SYNC_SLOW_MS);
        }
    }
    return EXIT_OK;
}

int jobs_kill_pid(struct ShellCtx *ctx, pid_t pid, int sig){
    jobs_reap(ctx, 0);
    int idx = -1;
    struct Job *j = (pid > 0) ? find_job_by_pid(pid, &idx) : NULL;
    int job_id = j ? j->id : 0;
    int was_stopped = (j && j->stopped[idx]) ? 1 : 0;

    if(kill(pid, sig) == -1){
        fprintf(stderr, "mysh: kill: (%d) - %s\n", (int)pid, strerror(errno));
        return EXIT_ERR;
    }
    if(is_term_signal(sig) && sig != SIGKILL && was_stopped){
        kill(pid, SIGCONT);
    }

    if(job_id > 0 && sig != 0){
        for(int step = 0; step < SYNC_POLL_STEPS; step++){
            jobs_reap(ctx, 0);
            j = find_job_by_id_exact(job_id);
            if(!j || j->done[idx]) break;
            if(is_stop_signal(sig) && j->stopped[idx]) break;
            if(sig == SIGCONT && !j->stopped[idx]) break;
            if(!is_stop_signal(sig) && sig != SIGCONT && !is_term_signal(sig)) break;
            sleep_ms(step < SYNC_FAST_STEPS ? SYNC_FAST_MS : SYNC_SLOW_MS);
        }
    }
    return EXIT_OK;
}

static void install_wait_sigint(struct ShellCtx *ctx, struct sigaction *old_sa, int *installed){
    *installed = 0;
    wait_interrupted = 0;
    if(ctx->interactive && !ctx->is_subshell){
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = wait_sigint_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        if(sigaction(SIGINT, &sa, old_sa) == 0){
            *installed = 1;
        }
    }
}

static void restore_wait_sigint(const struct sigaction *old_sa, int installed){
    if(installed){
        sigaction(SIGINT, old_sa, NULL);
    }
}

int jobs_wait_spec(struct ShellCtx *ctx, int job_spec){
    jobs_reap(ctx, 0);
    struct Job *j = find_job_by_spec(job_spec);
    if(!j){
        fprintf(stderr, "mysh: wait: задача не найдена\n");
        return EXIT_NOT_FOUND;
    }

    int job_id = j->id;
    int saved_status = j->last_status;
    struct sigaction old_sa;
    int sig_installed = 0;
    install_wait_sigint(ctx, &old_sa, &sig_installed);

    while(1){
        j = find_job_by_id_exact(job_id);
        if(!j) break;
        saved_status = j->last_status;
        if(j->state == JOB_STOPPED){
            saved_status = EXIT_SIG_BASE + SIGTSTP;
            break;
        }
        int st = 0;
        pid_t w = waitpid(-1, &st, WUNTRACED | WCONTINUED);
        if(w == -1){
            if(errno == EINTR){
                if(wait_interrupted){
                    ctx->interrupted = 1;
                    saved_status = EXIT_SIG_BASE + SIGINT;
                    break;
                }
                continue;
            }
            break;
        }
        int idx = -1;
        struct Job *ev_j = find_job_by_pid(w, &idx);
        if(ev_j && ev_j->id == job_id && (WIFEXITED(st) || WIFSIGNALED(st)) && idx == ev_j->count - 1){
            saved_status = decode_wait_status(st);
        }
        handle_wait_event(ctx, w, st, 0);
    }

    restore_wait_sigint(&old_sa, sig_installed);
    return saved_status;
}

int jobs_wait_pid(struct ShellCtx *ctx, pid_t pid){
    jobs_reap(ctx, 0);
    int idx = -1;
    struct Job *j = find_job_by_pid(pid, &idx);

    struct sigaction old_sa;
    int sig_installed = 0;
    install_wait_sigint(ctx, &old_sa, &sig_installed);

    int status = EXIT_NOT_FOUND;
    if(j){
        int job_id = j->id;
        while(1){
            j = find_job_by_id_exact(job_id);
            if(!j || j->done[idx]){
                if(status == EXIT_NOT_FOUND) status = EXIT_OK;
                break;
            }
            if(j->stopped[idx]){
                status = EXIT_SIG_BASE + SIGTSTP;
                break;
            }
            int st = 0;
            pid_t w = waitpid(-1, &st, WUNTRACED | WCONTINUED);
            if(w == -1){
                if(errno == EINTR){
                    if(wait_interrupted){
                        ctx->interrupted = 1;
                        status = EXIT_SIG_BASE + SIGINT;
                        break;
                    }
                    continue;
                }
                break;
            }
            if(w == pid && (WIFEXITED(st) || WIFSIGNALED(st))){
                status = decode_wait_status(st);
            }
            handle_wait_event(ctx, w, st, 0);
        }
    } else {
        int st = 0;
        while(1){
            pid_t w = waitpid(pid, &st, 0);
            if(w == -1){
                if(errno == EINTR){
                    if(wait_interrupted){
                        ctx->interrupted = 1;
                        status = EXIT_SIG_BASE + SIGINT;
                        break;
                    }
                    continue;
                }
                status = EXIT_NOT_FOUND;
                break;
            }
            status = decode_wait_status(st);
            break;
        }
    }

    restore_wait_sigint(&old_sa, sig_installed);
    return status;
}

static int has_running_jobs(void){
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used && jobs[i].state == JOB_RUNNING) return 1;
    }
    return 0;
}

int jobs_wait_all(struct ShellCtx *ctx){
    jobs_reap(ctx, 0);
    struct sigaction old_sa;
    int sig_installed = 0;
    install_wait_sigint(ctx, &old_sa, &sig_installed);

    int status = EXIT_OK;
    while(has_running_jobs()){
        int st = 0;
        pid_t w = waitpid(-1, &st, WUNTRACED | WCONTINUED);
        if(w == -1){
            if(errno == EINTR){
                if(wait_interrupted){
                    ctx->interrupted = 1;
                    status = EXIT_SIG_BASE + SIGINT;
                    break;
                }
                continue;
            }
            break;
        }
        handle_wait_event(ctx, w, st, 0);
    }

    restore_wait_sigint(&old_sa, sig_installed);
    return status;
}