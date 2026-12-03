/* builtins.h - интерфейс встроенных команд */
#ifndef BUILTINS_H
#define BUILTINS_H

#include "shell.h"

int is_builtin(const char *name);
int run_builtin(struct ShellCtx *ctx, int argc, char **argv);

#endif