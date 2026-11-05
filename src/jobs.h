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
void jobs_print(void);
int jobs_wait_fg(struct ShellCtx *ctx, pid_t pgid, const pid_t *pids, int count, const char *cmd);
int jobs_fg(struct ShellCtx *ctx, int job_id);
int jobs_bg(struct ShellCtx *ctx, int job_id);

#endif