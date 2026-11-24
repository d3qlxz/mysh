/* parser.h - структуры AST и интерфейс парсера */
#ifndef PARSER_H
#define PARSER_H

#include "lexer.h"

enum RedirType {
    R_IN,
    R_OUT,
    R_APP,
    R_DUP_IN,
    R_DUP_OUT,
    R_BOTH,
    R_HEREDOC,
    R_HEREDOC_STRIP,
    R_HERESTR
};

struct Redir {
    enum RedirType type;
    int fd;
    char *file;
    char *body;
    int quoted;
};

enum NodeType {
    NODE_SIMPLE,
    NODE_SUBSHELL,
    NODE_PIPE,
    NODE_AND_OR,
    NODE_LIST
};

struct ListItem {
    struct Node *cmd;
    int bg;
};

struct Node {
    enum NodeType type;
    char **argv;
    int *argv_quoted;
    int argc;
    struct Redir *redirs;
    int redir_cnt;
    struct Node *child;
    struct Node **cmds;
    int cmd_cnt;
    struct Node *left;
    struct Node *right;
    int op;
    struct ListItem *items;
    int item_cnt;
};

struct Node* parse_tokens(const struct TokenList *tl, int *err);
void dump_ast(const struct Node *n, int depth);
void free_ast(struct Node *n);

#endif