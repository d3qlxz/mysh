#ifndef BUILTINS_H
#define BUILTINS_H

#include "shell.h"
#include "parser.h"

int is_builtin(const char *name);
int run_builtin(struct ShellCtx *ctx, const struct Node *node);

#endif