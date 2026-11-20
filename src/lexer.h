/* lexer.h - типы токенов и интерфейс лексера */
#ifndef LEXER_H
#define LEXER_H

enum TokType {
    TOK_WORD,
    TOK_PIPE,
    TOK_BG,
    TOK_SEMI,
    TOK_AND,
    TOK_OR,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_REDIR_IN,
    TOK_REDIR_OUT,
    TOK_REDIR_APP,
    TOK_REDIR_DUP_IN,
    TOK_REDIR_DUP_OUT,
    TOK_REDIR_BOTH,
    TOK_REDIR_HEREDOC,
    TOK_REDIR_HEREDOC_STRIP,
    TOK_REDIR_HERESTR,
    TOK_EOF
};

struct Token {
    enum TokType type;
    char *val;
    int was_quoted;
    int is_assign;
    int redir_fd;
    char *heredoc_body;
};

struct TokenList {
    struct Token *items;
    int count;
    int cap;
};

int tokenize(const char *s, struct TokenList *list);
void dump_tokens(const struct TokenList *list);
void free_tokens(struct TokenList *list);
void format_unmarked(const char *src, char *out, int out_sz);

#endif