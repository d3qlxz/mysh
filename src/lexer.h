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
    TOK_EOF
};

struct Token {
    enum TokType type;
    char *val;
    int was_quoted;
    int is_assign;
};

struct TokenList {
    struct Token *items;
    int count;
    int cap;
};

int tokenize(const char *s, struct TokenList *list);
void dump_tokens(const struct TokenList *list);
void free_tokens(struct TokenList *list);

#endif