#include "jobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <errno.h>

#define MAX_JOBS 64

struct Job {
    int used;
    int id;
    pid_t pgid;
    pid_t *pids;
    int *done;
    int *stopped;
    int count;
    int last_status;
    int last_signaled;
    enum JobState state;
    char cmd[256];
};

static struct Job jobs[MAX_JOBS];
static int next_job_id = 1;

static int decode_wait_status(int st){
    if(WIFEXITED(st)) return WEXITSTATUS(st);
    if(WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    if(WIFSTOPPED(st)) return 128 + WSTOPSIG(st);
    return 1;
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
            append_str(buf, sz, off, n->argv[i]);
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

static int jobs_add_internal(pid_t pgid, const pid_t *pids, const int *done, const int *stopped,
                             int count, int last_status, enum JobState state, const char *cmd){
    if(count <= 0) return -1;
    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used){
            jobs[i].pids = (pid_t*)calloc((size_t)count, sizeof(pid_t));
            jobs[i].done = (int*)calloc((size_t)count, sizeof(int));
            jobs[i].stopped = (int*)calloc((size_t)count, sizeof(int));
            if(!jobs[i].pids || !jobs[i].done){
                job_free_slot(&jobs[i]);
                return -1;
            }
            if(!jobs[i].stopped){
                job_free_slot(&jobs[i]);
                return -1;
            }
            jobs[i].used = 1;
            jobs[i].id = next_job_id++;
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

static struct Job* find_job_by_id(int id){
    if(id <= 0){
        struct Job *best = NULL;
        for(int i = 0; i < MAX_JOBS; i++){
            if(jobs[i].used){
                if(!best || jobs[i].id > best->id) best = &jobs[i];
            }
        }
        return best;
    }
    for(int i = 0; i < MAX_JOBS; i++){
        if(jobs[i].used && jobs[i].id == id) return &jobs[i];
    }
    return NULL;
}

void jobs_reap(struct ShellCtx *ctx, int notify){
    int st = 0;
    pid_t pid;
    while((pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED)) > 0){
        int idx = -1;
        struct Job *j = find_job_by_pid(pid, &idx);
        if(!j) continue;

        if(WIFSTOPPED(st)){
            j->stopped[idx] = 1;
            if(j->state != JOB_STOPPED && all_done_or_stopped(j->done, j->stopped, j->count)){
                j->state = JOB_STOPPED;
                if(notify && ctx && ctx->interactive){
                    printf("[%d] Stopped\t%s\n", j->id, j->cmd);
                }
            }
        } else if(WIFCONTINUED(st)){
            j->stopped[idx] = 0;
            j->state = JOB_RUNNING;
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
                    printf("[%d] %s\t%s\n", j->id, label, j->cmd);
                }
                job_free_slot(j);
                update_next_id();
            }
        }
    }
}

void jobs_print(void){
    for(int i = 0; i < MAX_JOBS; i++){
        if(!jobs[i].used) continue;
        const char *st = (jobs[i].state == JOB_STOPPED) ? "Stopped" : "Running";
        printf("[%d] %-8s %d\t%s\n", jobs[i].id, st, (int)jobs[i].pgid, jobs[i].cmd);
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
        exit(1);
    }
    int last_st = 0;
    int was_stopped = 0;
    int ret = wait_group_fg(ctx, pgid, pids, done, stopped, count, &last_st, &was_stopped);
    if(was_stopped){
        int id = jobs_add_internal(pgid, pids, done, stopped, count, last_st, JOB_STOPPED, cmd);
        if(ctx->interactive && !ctx->is_subshell){
            if(id > 0){
                printf("\n[%d] Stopped\t%s\n", id, cmd ? cmd : "");
            } else {
                fprintf(stderr, "\nmysh: jobs: таблица задач переполнена (pgid %d)\n", (int)pgid);
            }
        }
    }
    free(done);
    free(stopped);
    return ret;
}

int jobs_fg(struct ShellCtx *ctx, int job_id){
    if(!ctx->job_control || ctx->is_subshell){
        fprintf(stderr, "mysh: fg: управление задачами недоступно\n");
        return 1;
    }
    jobs_reap(ctx, 1);
    struct Job *j = find_job_by_id(job_id);
    if(!j){
        fprintf(stderr, "mysh: fg: задача не найдена\n");
        return 1;
    }
    printf("%s\n", j->cmd);
    fflush(stdout);

    tcsetpgrp(ctx->tty_fd, j->pgid);
    if(kill(-j->pgid, SIGCONT) == -1 && errno != ESRCH){
        tcsetpgrp(ctx->tty_fd, ctx->shell_pgid);
        perror("mysh: fg: kill");
        return 1;
    }
    for(int i = 0; i < j->count; i++){
        j->stopped[i] = 0;
    }
    j->state = JOB_RUNNING;

    int was_stopped = 0;
    int ret = wait_group_fg(ctx, j->pgid, j->pids, j->done, j->stopped, j->count, &j->last_status, &was_stopped);
    if(was_stopped){
        j->state = JOB_STOPPED;
        printf("\n[%d] Stopped\t%s\n", j->id, j->cmd);
    } else {
        job_free_slot(j);
        update_next_id();
    }
    return ret;
}

int jobs_bg(struct ShellCtx *ctx, int job_id){
    if(!ctx->job_control || ctx->is_subshell){
        fprintf(stderr, "mysh: bg: управление задачами недоступно\n");
        return 1;
    }
    jobs_reap(ctx, 1);
    struct Job *j = find_job_by_id(job_id);
    if(!j){
        fprintf(stderr, "mysh: bg: задача не найдена\n");
        return 1;
    }
    for(int i = 0; i < j->count; i++){
        j->stopped[i] = 0;
    }
    if(j->state == JOB_STOPPED){
        if(kill(-j->pgid, SIGCONT) == -1){
            perror("mysh: bg: kill");
            return 1;
        }
        j->state = JOB_RUNNING;
    }
    printf("[%d] %s &\n", j->id, j->cmd);
    return 0;
}