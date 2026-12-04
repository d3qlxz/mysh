/* exec.h - интерфейс исполнителя AST */
#ifndef EXEC_H
#define EXEC_H

#include "shell.h"
#include "parser.h"

int exec_node(struct ShellCtx *ctx, const struct Node *node, int bg);

#endif