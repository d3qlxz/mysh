/* jobs.h - интерфейс таблицы заданий и управления процессами */
#ifndef JOBS_H
#define JOBS_H

#include "shell.h"
#include "parser.h"
#include <sys/types.h>

enum JobState {
    JOB_RUNNING,
    JOB_STOPPED
};

void jobs_init(void);
void jobs_cleanup(void);
void jobs_format_cmd(const struct Node *n, char *buf, size_t sz);
int jobs_add(pid_t pgid, const pid_t *pids, int count, enum JobState state, const char *cmd);
void jobs_reap(struct ShellCtx *ctx, int notify);
void jobs_print(int mode);
int jobs_has_stopped_any(void);
void jobs_terminate_stopped(void);
int jobs_wait_fg(struct ShellCtx *ctx, pid_t pgid, const pid_t *pids, int count, const char *cmd);
int jobs_fg(struct ShellCtx *ctx, int job_spec);
int jobs_bg(struct ShellCtx *ctx, int job_spec);
int jobs_kill_spec(struct ShellCtx *ctx, int job_spec, int sig);
int jobs_kill_pid(struct ShellCtx *ctx, pid_t pid, int sig);
int jobs_wait_spec(struct ShellCtx *ctx, int job_spec);
int jobs_wait_pid(struct ShellCtx *ctx, pid_t pid);
int jobs_wait_all(struct ShellCtx *ctx);

#endif