#include "lexer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static void* xmalloc(size_t sz){
    void *p = malloc(sz);
    if(!p){
        perror("mysh: malloc");
        exit(1);
    }
    return p;
}

static void* xrealloc(void *ptr, size_t sz){
    void *p = realloc(ptr, sz);
    if(!p){
        perror("mysh: realloc");
        exit(1);
    }
    return p;
}

static char* xstrdup(const char *s){
    size_t len = strlen(s) + 1;
    char *p = (char*)xmalloc(len);
    memcpy(p, s, len);
    return p;
}

static void add_tok(struct TokenList *l, enum TokType t, const char *v, int quoted, int assign){
    if(l->count >= l->cap){
        l->cap = (l->cap == 0) ? 16 : l->cap * 2;
        l->items = (struct Token*)xrealloc(l->items, sizeof(struct Token) * (size_t)l->cap);
    }
    l->items[l->count].type = t;
    l->items[l->count].val = v ? xstrdup(v) : NULL;
    l->items[l->count].was_quoted = quoted;
    l->items[l->count].is_assign = assign;
    l->count++;
}

static int is_meta(char c){
    if(c == ' ' || c == '\t') return 1;
    if(c == '\n' || c == '|') return 1;
    if(c == '&' || c == ';') return 1;
    if(c == '(' || c == ')') return 1;
    if(c == '<' || c == '>') return 1;
    return 0;
}

static int is_redir_tok(enum TokType t){
    if(t == TOK_REDIR_IN || t == TOK_REDIR_OUT) return 1;
    if(t == TOK_REDIR_APP) return 1;
    return 0;
}

static int all_digits(const char *s){
    if(!s || !s[0]) return 0;
    for(size_t i = 0; s[i]; i++){
        if(!isdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int is_dollar_expansion(char next){
    if(isalnum((unsigned char)next) || next == '_') return 1;
    if(next == '?' || next == '(') return 1;
    if(next == '{' || next == '$') return 1;
    if(next == '!' || next == '#') return 1;
    if(next == '@' || next == '*') return 1;
    if(next == '-') return 1;
    return 0;
}

static int is_unquoted_dollar_ext(char next){
    if(is_dollar_expansion(next)) return 1;
    if(next == '\'' || next == '"') return 1;
    return 0;
}

static int is_unsupported_redir_pair(char a, char b){
    if(a == '>' && b == '|') return 1;
    if(a == '<' && b == '>') return 1;
    if(a == '<' && b == '<') return 1;
    if(a == '&' && b == '>') return 1;
    if(a == '>' && b == '&') return 1;
    if(a == '<' && b == '&') return 1;
    return 0;
}

static char* preprocess_continuations(const char *s){
    size_t n = strlen(s);
    char *out = (char*)xmalloc(n + 1);
    size_t w = 0;
    int state = 0;
    int at_word_start = 1;

    for(size_t i = 0; i < n; i++){
        char c = s[i];
        if(state == 0){
            if(c == '#' && at_word_start){
                while(i < n && s[i] != '\n'){
                    out[w++] = s[i++];
                }
                if(i < n) out[w++] = s[i];
                at_word_start = 1;
                continue;
            }
            if(c == '\\'){
                if(s[i + 1] == '\n'){
                    i++;
                    continue;
                }
                if(s[i + 1] == '\r' && s[i + 2] == '\n'){
                    i += 2;
                    continue;
                }
                out[w++] = c;
                if(i + 1 < n){
                    out[w++] = s[++i];
                }
                at_word_start = 0;
                continue;
            }
            if(c == '\''){
                state = 1;
                at_word_start = 0;
            } else if(c == '"'){
                state = 2;
                at_word_start = 0;
            } else if(is_meta(c) || c == '\r'){
                at_word_start = 1;
            } else {
                at_word_start = 0;
            }
            out[w++] = c;
        } else if(state == 1){
            if(c == '\'') state = 0;
            out[w++] = c;
        } else if(state == 2){
            if(c == '\\'){
                if(s[i + 1] == '\n'){
                    i++;
                    continue;
                }
                if(s[i + 1] == '\r' && s[i + 2] == '\n'){
                    i += 2;
                    continue;
                }
                out[w++] = c;
                if(s[i + 1] == '"' || s[i + 1] == '\\'){
                    out[w++] = s[++i];
                }
                continue;
            }
            if(c == '"') state = 0;
            out[w++] = c;
        }
    }
    out[w] = '\0';
    return out;
}

static int is_space_or_nl(char c){
    if(c == ' ' || c == '\t') return 1;
    if(c == '\r' || c == '\n') return 1;
    return 0;
}

static int has_following_command(const char *s, size_t pos, size_t n){
    while(pos < n){
        while(pos < n && is_space_or_nl(s[pos])){
            pos++;
        }
        if(pos < n && s[pos] == '#'){
            while(pos < n && s[pos] != '\n') pos++;
            continue;
        }
        break;
    }
    if(pos >= n) return 0;
    if(s[pos] == ')') return 0;
    return 1;
}

int tokenize(const char *raw_s, struct TokenList *list){
    if(!list) return -1;
    list->items = NULL;
    list->count = 0;
    list->cap = 0;

    if(!raw_s){
        add_tok(list, TOK_EOF, NULL, 0, 0);
        return 0;
    }

    char *s = preprocess_continuations(raw_s);
    size_t i = 0;
    size_t n = strlen(s);

    while(i < n){
        while(i < n){
            if(s[i] == ' ' || s[i] == '\t'){
                i++;
            } else if(s[i] == '\r'){
                i++;
            } else if(s[i] == '\n'){
                if(list->count > 0){
                    enum TokType prev = list->items[list->count - 1].type;
                    if(is_redir_tok(prev)){
                        add_tok(list, TOK_SEMI, ";", 0, 0);
                    } else if((prev == TOK_WORD || prev == TOK_RPAREN) && has_following_command(s, i + 1, n)){
                        add_tok(list, TOK_SEMI, ";", 0, 0);
                    }
                }
                i++;
            } else {
                break;
            }
        }
        if(i >= n) break;

        if(s[i] == '#'){
            while(i < n && s[i] != '\n') i++;
            continue;
        }

        if(s[i] == ';' && (s[i + 1] == ';' || s[i + 1] == '&')){
            fprintf(stderr, "mysh: lexer: оператор '%c%c' не входит в базу\n", s[i], s[i + 1]);
            free(s);
            free_tokens(list);
            return -1;
        }
        if(s[i] == '|' && s[i + 1] == '&'){
            fprintf(stderr, "mysh: lexer: оператор '|&' не входит в базу\n");
            free(s);
            free_tokens(list);
            return -1;
        }
        if(is_unsupported_redir_pair(s[i], s[i + 1])){
            fprintf(stderr, "mysh: lexer: оператор перенаправления '%c%c' не входит в базу\n", s[i], s[i + 1]);
            free(s);
            free_tokens(list);
            return -1;
        }

        if(s[i] == '|' && s[i + 1] == '|'){ add_tok(list, TOK_OR, "||", 0, 0); i += 2; continue; }
        if(s[i] == '&' && s[i + 1] == '&'){ add_tok(list, TOK_AND, "&&", 0, 0); i += 2; continue; }
        if(s[i] == '>' && s[i + 1] == '>'){ add_tok(list, TOK_REDIR_APP, ">>", 0, 0); i += 2; continue; }
        if(s[i] == '|'){ add_tok(list, TOK_PIPE, "|", 0, 0); i++; continue; }
        if(s[i] == '&'){ add_tok(list, TOK_BG, "&", 0, 0); i++; continue; }
        if(s[i] == ';'){ add_tok(list, TOK_SEMI, ";", 0, 0); i++; continue; }
        if(s[i] == '('){ add_tok(list, TOK_LPAREN, "(", 0, 0); i++; continue; }
        if(s[i] == ')'){ add_tok(list, TOK_RPAREN, ")", 0, 0); i++; continue; }
        if(s[i] == '<'){ add_tok(list, TOK_REDIR_IN, "<", 0, 0); i++; continue; }
        if(s[i] == '>'){ add_tok(list, TOK_REDIR_OUT, ">", 0, 0); i++; continue; }

        if(s[i] == '~'){
            fprintf(stderr, "mysh: lexer: раскрытие тильды '~' не входит в базу\n");
            free(s);
            free_tokens(list);
            return -1;
        }

        char *buf = (char*)xmalloc(n + 1);
        size_t bi = 0;
        int quoted = 0;
        int valid_ident_prefix = 1;
        int unquoted_assign = 0;

        while(i < n && !is_meta(s[i]) && s[i] != '\r'){
            if(s[i] == '\\'){
                quoted = 1;
                if(!unquoted_assign) valid_ident_prefix = 0;
                i++;
                if(i >= n){
                    free(buf);
                    free(s);
                    fprintf(stderr, "mysh: lexer: незавершенное экранирование '\\' в конце строки\n");
                    free_tokens(list);
                    return -1;
                }
                buf[bi++] = s[i++];
            } else if(s[i] == '\''){
                quoted = 1;
                if(!unquoted_assign) valid_ident_prefix = 0;
                i++;
                while(i < n && s[i] != '\''){
                    buf[bi++] = s[i++];
                }
                if(i >= n){
                    free(buf);
                    free(s);
                    fprintf(stderr, "mysh: lexer: незакрытая одинарная кавычка\n");
                    free_tokens(list);
                    return -1;
                }
                i++;
            } else if(s[i] == '"'){
                quoted = 1;
                if(!unquoted_assign) valid_ident_prefix = 0;
                i++;
                while(i < n && s[i] != '"'){
                    if(s[i] == '\\'){
                        if(s[i + 1] == '"' || s[i + 1] == '\\'){
                            i++;
                            buf[bi++] = s[i++];
                            continue;
                        }
                        if(s[i + 1] == '\0'){
                            free(buf);
                            free(s);
                            fprintf(stderr, "mysh: lexer: незакрытая двойная кавычка\n");
                            free_tokens(list);
                            return -1;
                        }
                        buf[bi++] = s[i++];
                        buf[bi++] = s[i++];
                    } else if((s[i] == '$' && is_dollar_expansion(s[i + 1])) || s[i] == '`'){
                        free(buf);
                        free(s);
                        fprintf(stderr, "mysh: lexer: подстановки '$' и '`' внутри двойных кавычек не входят в базу\n");
                        free_tokens(list);
                        return -1;
                    } else {
                        buf[bi++] = s[i++];
                    }
                }
                if(i >= n){
                    free(buf);
                    free(s);
                    fprintf(stderr, "mysh: lexer: незакрытая двойная кавычка\n");
                    free_tokens(list);
                    return -1;
                }
                i++;
            } else {
                if((s[i] == '$' && is_unquoted_dollar_ext(s[i + 1])) || s[i] == '`'){
                    free(buf);
                    free(s);
                    fprintf(stderr, "mysh: lexer: подстановки переменных и команд ('$', '`') не входят в базу\n");
                    free_tokens(list);
                    return -1;
                }
                if(s[i] == '*' || s[i] == '?'){
                    fprintf(stderr, "mysh: lexer: шаблоны имён файлов ('%c') не входят в базу\n", s[i]);
                    free(buf);
                    free(s);
                    free_tokens(list);
                    return -1;
                }
                if(s[i] == '['){
                    fprintf(stderr, "mysh: lexer: шаблоны имён файлов ('[') не входят в базу\n");
                    free(buf);
                    free(s);
                    free_tokens(list);
                    return -1;
                }
                if(!unquoted_assign && valid_ident_prefix){
                    if(s[i] == '=' && bi > 0){
                        unquoted_assign = 1;
                    } else if(bi == 0){
                        if(!isalpha((unsigned char)s[i]) && s[i] != '_') valid_ident_prefix = 0;
                    } else {
                        if(!isalnum((unsigned char)s[i]) && s[i] != '_') valid_ident_prefix = 0;
                    }
                }
                buf[bi++] = s[i++];
            }
        }
        buf[bi] = '\0';

        int is_fd_prefix = 0;
        if(!quoted){
            if(all_digits(buf)) is_fd_prefix = 1;
            if(bi >= 2 && buf[0] == '{' && buf[bi - 1] == '}') is_fd_prefix = 1;
        }
        if(is_fd_prefix && i < n && (s[i] == '<' || s[i] == '>')){
            free(buf);
            free(s);
            fprintf(stderr, "mysh: lexer: перенаправления с явным дескриптором не входят в базу\n");
            free_tokens(list);
            return -1;
        }

        if(bi > 0 || quoted){
            add_tok(list, TOK_WORD, buf, quoted, unquoted_assign);
        }
        free(buf);
    }

    free(s);
    add_tok(list, TOK_EOF, NULL, 0, 0);
    return 0;
}

void dump_tokens(const struct TokenList *list){
    if(!list) return;
    const char *names[] = {
        "WORD", "PIPE", "BG", "SEMI", "AND", "OR",
        "LPAREN", "RPAREN", "REDIR_IN", "REDIR_OUT", "REDIR_APP", "EOF"
    };
    for(int i = 0; i < list->count; i++){
        if(list->items[i].type == TOK_EOF) break;
        printf("%s", names[list->items[i].type]);
        if(list->items[i].val) printf("(%s)", list->items[i].val);
        puts("");
    }
}

void free_tokens(struct TokenList *list){
    if(!list) return;
    for(int i = 0; i < list->count; i++){
        free(list->items[i].val);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}