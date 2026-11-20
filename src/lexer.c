/* lexer.c - лексический анализатор */
#include "lexer.h"
#include "shell.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#define MAX_FD_NUM        1023
#define MAX_INLINE_HD     32
#define INIT_TOK_CAP      16
#define INIT_SB_CAP       32

struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
};

static void* xmalloc(size_t sz){
    void *p = malloc(sz);
    if(!p){
        perror("mysh: malloc");
        exit(EXIT_ERR);
    }
    return p;
}

static void* xrealloc(void *ptr, size_t sz){
    void *p = realloc(ptr, sz);
    if(!p){
        perror("mysh: realloc");
        exit(EXIT_ERR);
    }
    return p;
}

static char* xstrdup(const char *s){
    size_t len = strlen(s) + 1;
    char *p = (char*)xmalloc(len);
    memcpy(p, s, len);
    return p;
}

static void sb_init(struct StrBuf *sb){
    sb->cap = INIT_SB_CAP;
    sb->len = 0;
    sb->data = (char*)xmalloc(sb->cap);
    sb->data[0] = '\0';
}

static void sb_push(struct StrBuf *sb, char c){
    if(sb->len + 2 > sb->cap){
        sb->cap *= 2;
        sb->data = (char*)xrealloc(sb->data, sb->cap);
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_push_lit(struct StrBuf *sb, char c){
    if(c == EXP_MARK){
        sb_push(sb, EXP_MARK);
        sb_push(sb, EXP_MARK);
    } else {
        sb_push(sb, c);
    }
}

static void sb_free(struct StrBuf *sb){
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void add_tok(struct TokenList *l, enum TokType t, const char *v, int quoted, int assign, int fd){
    if(l->count >= l->cap){
        l->cap = (l->cap == 0) ? INIT_TOK_CAP : l->cap * 2;
        l->items = (struct Token*)xrealloc(l->items, sizeof(struct Token) * (size_t)l->cap);
    }
    l->items[l->count].type = t;
    l->items[l->count].val = v ? xstrdup(v) : NULL;
    l->items[l->count].was_quoted = quoted;
    l->items[l->count].is_assign = assign;
    l->items[l->count].redir_fd = fd;
    l->items[l->count].heredoc_body = NULL;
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
    if(t == TOK_REDIR_APP || t == TOK_REDIR_DUP_IN) return 1;
    if(t == TOK_REDIR_DUP_OUT || t == TOK_REDIR_BOTH) return 1;
    if(t == TOK_REDIR_HEREDOC || t == TOK_REDIR_HEREDOC_STRIP) return 1;
    if(t == TOK_REDIR_HERESTR) return 1;
    return 0;
}

static int all_digits(const char *s){
    if(!s || !s[0]) return 0;
    for(size_t i = 0; s[i]; i++){
        if(!isdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int parse_fd_num(const char *s, int *out_fd){
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if(errno == ERANGE || !end || *end != '\0') return -1;
    if(v < 0 || v > MAX_FD_NUM) return -1;
    *out_fd = (int)v;
    return 0;
}

static int encode_dollar(const char *s, size_t n, size_t *idx, struct StrBuf *sb){
    size_t i = *idx;
    if(i + 1 >= n){
        sb_push_lit(sb, '$');
        *idx = i + 1;
        return 0;
    }
    char nxt = s[i + 1];
    if(nxt == '?'){
        sb_push(sb, EXP_MARK);
        sb_push(sb, '?');
        *idx = i + 2;
        return 0;
    }
    if(nxt == '$'){
        sb_push(sb, EXP_MARK);
        sb_push(sb, '$');
        *idx = i + 2;
        return 0;
    }
    if(nxt == '{'){
        size_t j = i + 2;
        if(j >= n){
            fprintf(stderr, "mysh: lexer: незакрытая подстановка '${'\n");
            return -1;
        }
        sb_push(sb, EXP_MARK);
        sb_push(sb, '{');
        if((s[j] == '?' || s[j] == '$') && j + 1 < n && s[j + 1] == '}'){
            sb_push(sb, s[j]);
            sb_push(sb, '}');
            *idx = j + 2;
            return 0;
        }
        if(!isalpha((unsigned char)s[j]) && s[j] != '_'){
            fprintf(stderr, "mysh: lexer: недопустимое имя переменной в '${...}'\n");
            return -1;
        }
        while(j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')){
            sb_push(sb, s[j++]);
        }
        if(j >= n || s[j] != '}'){
            fprintf(stderr, "mysh: lexer: незакрытая подстановка '${...}'\n");
            return -1;
        }
        sb_push(sb, '}');
        *idx = j + 1;
        return 0;
    }
    if(isalpha((unsigned char)nxt) || nxt == '_'){
        size_t j = i + 1;
        sb_push(sb, EXP_MARK);
        sb_push(sb, '{');
        while(j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')){
            sb_push(sb, s[j++]);
        }
        sb_push(sb, '}');
        *idx = j;
        return 0;
    }
    if(nxt == '('){
        fprintf(stderr, "mysh: lexer: подстановка команд '$(...)' не поддерживается\n");
        return -1;
    }
    if(nxt == '\'' || nxt == '"'){
        fprintf(stderr, "mysh: lexer: ANSI-кавычки '$%c' не поддерживаются\n", nxt);
        return -1;
    }
    sb_push_lit(sb, '$');
    *idx = i + 1;
    return 0;
}

static char* preprocess_continuations(const char *s){
    size_t n = strlen(s);
    char *out = (char*)xmalloc(n + 1);
    size_t w = 0;
    int state = 0;
    int at_word_start = 1;
    int saw_heredoc = 0;

    for(size_t i = 0; i < n; i++){
        char c = s[i];
        if(saw_heredoc){
            out[w++] = c;
            continue;
        }
        if(state == 0){
            if(c == '#' && at_word_start){
                while(i < n && s[i] != '\n'){
                    out[w++] = s[i++];
                }
                if(i < n) out[w++] = s[i];
                at_word_start = 1;
                continue;
            }
            if(c == '<' && i + 1 < n && s[i + 1] == '<'){
                if(!(i + 2 < n && s[i + 2] == '<')){
                    saw_heredoc = 1;
                }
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
                if(s[i + 1] == '"' || s[i + 1] == '\\' || s[i + 1] == '$'){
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
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static int has_following_command(const char *s, size_t pos, size_t n){
    while(pos < n){
        while(pos < n && is_space_or_nl(s[pos])) pos++;
        if(pos < n && s[pos] == '#'){
            while(pos < n && s[pos] != '\n') pos++;
            continue;
        }
        break;
    }
    if(pos >= n || s[pos] == ')') return 0;
    return 1;
}

static char* consume_inline_heredoc(const char *s, size_t n, size_t *pos, const char *delim, int strip_tabs){
    struct StrBuf body;
    sb_init(&body);
    size_t i = *pos;

    while(i < n){
        size_t line_start = i;
        while(i < n && s[i] != '\n') i++;
        size_t line_end = i;
        if(line_end > line_start && s[line_end - 1] == '\r') line_end--;
        if(i < n && s[i] == '\n') i++;

        size_t cmp_start = line_start;
        if(strip_tabs){
            while(cmp_start < line_end && s[cmp_start] == '\t') cmp_start++;
        }
        size_t cmp_len = line_end - cmp_start;
        if(cmp_len == strlen(delim) && memcmp(s + cmp_start, delim, cmp_len) == 0){
            *pos = i;
            return body.data;
        }
        for(size_t k = cmp_start; k < line_end; k++){
            sb_push(&body, s[k]);
        }
        sb_push(&body, '\n');
    }

    *pos = i;
    return body.data;
}

static int emit_redir_op(const char *s, size_t n, size_t *idx, struct TokenList *list, int explicit_fd){
    size_t i = *idx;
    if(s[i] == '>' && i + 1 < n && s[i + 1] == '|'){
        fprintf(stderr, "mysh: lexer: оператор '>|' не поддерживается\n");
        return -1;
    }
    if(s[i] == '<' && i + 1 < n && s[i + 1] == '>'){
        fprintf(stderr, "mysh: lexer: оператор '<>' не поддерживается\n");
        return -1;
    }
    if(s[i] == '<' && i + 2 < n && s[i + 1] == '<' && s[i + 2] == '<'){
        add_tok(list, TOK_REDIR_HERESTR, "<<<", 0, 0, explicit_fd >= 0 ? explicit_fd : 0);
        *idx = i + 3;
        return 1;
    }
    if(s[i] == '<' && i + 2 < n && s[i + 1] == '<' && s[i + 2] == '-'){
        add_tok(list, TOK_REDIR_HEREDOC_STRIP, "<<-", 0, 0, explicit_fd >= 0 ? explicit_fd : 0);
        *idx = i + 3;
        return 1;
    }
    if(s[i] == '<' && i + 1 < n && s[i + 1] == '<'){
        add_tok(list, TOK_REDIR_HEREDOC, "<<", 0, 0, explicit_fd >= 0 ? explicit_fd : 0);
        *idx = i + 2;
        return 1;
    }
    if(s[i] == '<' && i + 1 < n && s[i + 1] == '&'){
        add_tok(list, TOK_REDIR_DUP_IN, "<&", 0, 0, explicit_fd >= 0 ? explicit_fd : 0);
        *idx = i + 2;
        return 1;
    }
    if(s[i] == '>' && i + 1 < n && s[i + 1] == '&'){
        add_tok(list, TOK_REDIR_DUP_OUT, ">&", 0, 0, explicit_fd >= 0 ? explicit_fd : 1);
        *idx = i + 2;
        return 1;
    }
    if(s[i] == '>' && i + 1 < n && s[i + 1] == '>'){
        add_tok(list, TOK_REDIR_APP, ">>", 0, 0, explicit_fd >= 0 ? explicit_fd : 1);
        *idx = i + 2;
        return 1;
    }
    if(s[i] == '<'){
        add_tok(list, TOK_REDIR_IN, "<", 0, 0, explicit_fd >= 0 ? explicit_fd : 0);
        *idx = i + 1;
        return 1;
    }
    if(s[i] == '>'){
        add_tok(list, TOK_REDIR_OUT, ">", 0, 0, explicit_fd >= 0 ? explicit_fd : 1);
        *idx = i + 1;
        return 1;
    }
    return 0;
}

int tokenize(const char *raw_s, struct TokenList *list){
    if(!list) return -1;
    list->items = NULL;
    list->count = 0;
    list->cap = 0;

    if(!raw_s){
        add_tok(list, TOK_EOF, NULL, 0, 0, -1);
        return 0;
    }

    char *s = preprocess_continuations(raw_s);
    size_t i = 0;
    size_t n = strlen(s);

    int pending_hd_idx[MAX_INLINE_HD];
    int pending_hd_strip[MAX_INLINE_HD];
    int pending_hd_cnt = 0;

    while(i < n){
        while(i < n){
            if(s[i] == ' ' || s[i] == '\t' || s[i] == '\r'){
                i++;
            } else if(s[i] == '\n'){
                i++;
                if(pending_hd_cnt > 0){
                    for(int h = 0; h < pending_hd_cnt; h++){
                        int tidx = pending_hd_idx[h];
                        char delim_plain[512];
                        format_unmarked(list->items[tidx].val, delim_plain, (int)sizeof(delim_plain));
                        list->items[tidx].heredoc_body =
                            consume_inline_heredoc(s, n, &i, delim_plain, pending_hd_strip[h]);
                    }
                    pending_hd_cnt = 0;
                }
                if(list->count > 0){
                    enum TokType prev = list->items[list->count - 1].type;
                    if(is_redir_tok(prev)){
                        add_tok(list, TOK_SEMI, ";", 0, 0, -1);
                    } else if((prev == TOK_WORD || prev == TOK_RPAREN) && has_following_command(s, i, n)){
                        add_tok(list, TOK_SEMI, ";", 0, 0, -1);
                    }
                }
            } else {
                break;
            }
        }
        if(i >= n) break;

        if(s[i] == '#'){
            while(i < n && s[i] != '\n') i++;
            continue;
        }

        if(s[i] == ';' && i + 1 < n && (s[i + 1] == ';' || s[i + 1] == '&')){
            fprintf(stderr, "mysh: lexer: оператор '%c%c' не поддерживается\n", s[i], s[i + 1]);
            free(s);
            free_tokens(list);
            return -1;
        }
        if(s[i] == '|' && i + 1 < n && s[i + 1] == '&'){
            fprintf(stderr, "mysh: lexer: оператор '|&' не поддерживается\n");
            free(s);
            free_tokens(list);
            return -1;
        }
        if(s[i] == '&' && i + 1 < n && s[i + 1] == '>'){
            add_tok(list, TOK_REDIR_BOTH, "&>", 0, 0, 1);
            i += 2;
            continue;
        }
        if(s[i] == '|' && i + 1 < n && s[i + 1] == '|'){ add_tok(list, TOK_OR, "||", 0, 0, -1); i += 2; continue; }
        if(s[i] == '&' && i + 1 < n && s[i + 1] == '&'){ add_tok(list, TOK_AND, "&&", 0, 0, -1); i += 2; continue; }
        if(s[i] == '|'){ add_tok(list, TOK_PIPE, "|", 0, 0, -1); i++; continue; }
        if(s[i] == '&'){ add_tok(list, TOK_BG, "&", 0, 0, -1); i++; continue; }
        if(s[i] == ';'){ add_tok(list, TOK_SEMI, ";", 0, 0, -1); i++; continue; }
        if(s[i] == '('){ add_tok(list, TOK_LPAREN, "(", 0, 0, -1); i++; continue; }
        if(s[i] == ')'){ add_tok(list, TOK_RPAREN, ")", 0, 0, -1); i++; continue; }
        if(s[i] == '<' || s[i] == '>'){
            if(emit_redir_op(s, n, &i, list, -1) == -1){
                free(s);
                free_tokens(list);
                return -1;
            }
            continue;
        }

        if(s[i] == '~'){
            fprintf(stderr, "mysh: lexer: раскрытие тильды '~' не поддерживается\n");
            free(s);
            free_tokens(list);
            return -1;
        }

        struct StrBuf sb;
        sb_init(&sb);
        int quoted = 0;
        int valid_ident_prefix = 1;
        int unquoted_assign = 0;
        int is_hd_delim = (list->count > 0 &&
            (list->items[list->count - 1].type == TOK_REDIR_HEREDOC ||
             list->items[list->count - 1].type == TOK_REDIR_HEREDOC_STRIP));

        while(i < n && !is_meta(s[i]) && s[i] != '\r'){
            if(s[i] == '\\'){
                quoted = 1;
                if(!unquoted_assign) valid_ident_prefix = 0;
                i++;
                if(i >= n){
                    sb_free(&sb);
                    free(s);
                    fprintf(stderr, "mysh: lexer: незавершенное экранирование '\\' в конце строки\n");
                    free_tokens(list);
                    return -1;
                }
                sb_push_lit(&sb, s[i++]);
            } else if(s[i] == '\''){
                quoted = 1;
                if(!unquoted_assign) valid_ident_prefix = 0;
                i++;
                while(i < n && s[i] != '\''){
                    sb_push_lit(&sb, s[i++]);
                }
                if(i >= n){
                    sb_free(&sb);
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
                        if(i + 1 >= n){
                            sb_free(&sb);
                            free(s);
                            fprintf(stderr, "mysh: lexer: незакрытая двойная кавычка\n");
                            free_tokens(list);
                            return -1;
                        }
                        if(s[i + 1] == '"' || s[i + 1] == '\\' || s[i + 1] == '$'){
                            i++;
                            sb_push_lit(&sb, s[i++]);
                            continue;
                        }
                        sb_push_lit(&sb, s[i++]);
                        sb_push_lit(&sb, s[i++]);
                    } else if(s[i] == '$' && !is_hd_delim){
                        if(encode_dollar(s, n, &i, &sb) == -1){
                            sb_free(&sb);
                            free(s);
                            free_tokens(list);
                            return -1;
                        }
                    } else if(s[i] == '`'){
                        sb_free(&sb);
                        free(s);
                        fprintf(stderr, "mysh: lexer: подстановка команд '`' не поддерживается\n");
                        free_tokens(list);
                        return -1;
                    } else {
                        sb_push_lit(&sb, s[i++]);
                    }
                }
                if(i >= n){
                    sb_free(&sb);
                    free(s);
                    fprintf(stderr, "mysh: lexer: незакрытая двойная кавычка\n");
                    free_tokens(list);
                    return -1;
                }
                i++;
            } else {
                if(s[i] == '$' && !is_hd_delim){
                    if(!unquoted_assign) valid_ident_prefix = 0;
                    if(encode_dollar(s, n, &i, &sb) == -1){
                        sb_free(&sb);
                        free(s);
                        free_tokens(list);
                        return -1;
                    }
                    continue;
                }
                if(s[i] == '`'){
                    sb_free(&sb);
                    free(s);
                    fprintf(stderr, "mysh: lexer: подстановка команд '`' не поддерживается\n");
                    free_tokens(list);
                    return -1;
                }
                if(s[i] == '*' || s[i] == '?' || s[i] == '['){
                    fprintf(stderr, "mysh: lexer: шаблоны имён файлов ('%c') не поддерживаются\n", s[i]);
                    sb_free(&sb);
                    free(s);
                    free_tokens(list);
                    return -1;
                }
                if(!unquoted_assign && valid_ident_prefix){
                    if(s[i] == '=' && sb.len > 0){
                        unquoted_assign = 1;
                    } else if(sb.len == 0){
                        if(!isalpha((unsigned char)s[i]) && s[i] != '_') valid_ident_prefix = 0;
                    } else {
                        if(!isalnum((unsigned char)s[i]) && s[i] != '_') valid_ident_prefix = 0;
                    }
                }
                sb_push_lit(&sb, s[i++]);
            }
        }

        if(!quoted && sb.len >= 2 && sb.data[0] == '{' && sb.data[sb.len - 1] == '}' &&
           i < n && (s[i] == '<' || s[i] == '>')){
            fprintf(stderr, "mysh: lexer: перенаправление '{fd}>' не поддерживается\n");
            sb_free(&sb);
            free(s);
            free_tokens(list);
            return -1;
        }

        if(!quoted && all_digits(sb.data) && i < n && (s[i] == '<' || s[i] == '>')){
            int fd = -1;
            if(parse_fd_num(sb.data, &fd) == -1){
                fprintf(stderr, "mysh: lexer: недопустимый номер дескриптора '%s'\n", sb.data);
                sb_free(&sb);
                free(s);
                free_tokens(list);
                return -1;
            }
            sb_free(&sb);
            if(emit_redir_op(s, n, &i, list, fd) == -1){
                free(s);
                free_tokens(list);
                return -1;
            }
            continue;
        }

        if(sb.len > 0 || quoted){
            add_tok(list, TOK_WORD, sb.data, quoted, unquoted_assign, -1);
            if(is_hd_delim && pending_hd_cnt < MAX_INLINE_HD){
                pending_hd_idx[pending_hd_cnt] = list->count - 1;
                pending_hd_strip[pending_hd_cnt] =
                    (list->items[list->count - 2].type == TOK_REDIR_HEREDOC_STRIP);
                pending_hd_cnt++;
            }
        }
        sb_free(&sb);
    }

    free(s);
    add_tok(list, TOK_EOF, NULL, 0, 0, -1);
    return 0;
}

void format_unmarked(const char *src, char *out, int out_sz){
    if(!out || out_sz <= 0) return;
    out[0] = '\0';
    if(!src) return;

    int w = 0;
    for(size_t i = 0; src[i] && w + 1 < out_sz; ){
        if(src[i] == EXP_MARK){
            char nxt = src[i + 1];
            if(nxt == EXP_MARK){
                out[w++] = EXP_MARK;
                i += 2;
            } else if(nxt == '?' || nxt == '$'){
                if(w + 2 < out_sz){
                    out[w++] = '$';
                    out[w++] = nxt;
                }
                i += 2;
            } else if(nxt == '{'){
                i += 2;
                if(w + 1 < out_sz) out[w++] = '$';
                while(src[i] && src[i] != '}'){
                    if(w + 1 < out_sz) out[w++] = src[i];
                    i++;
                }
                if(src[i] == '}') i++;
            } else {
                i++;
            }
        } else {
            out[w++] = src[i++];
        }
    }
    out[w] = '\0';
}

void dump_tokens(const struct TokenList *list){
    if(!list) return;
    const char *names[] = {
        "WORD", "PIPE", "BG", "SEMI", "AND", "OR",
        "LPAREN", "RPAREN", "REDIR_IN", "REDIR_OUT", "REDIR_APP",
        "REDIR_DUP_IN", "REDIR_DUP_OUT", "REDIR_BOTH",
        "REDIR_HEREDOC", "REDIR_HEREDOC_STRIP", "REDIR_HERESTR", "EOF"
    };
    for(int i = 0; i < list->count; i++){
        if(list->items[i].type == TOK_EOF) break;
        printf("%s", names[list->items[i].type]);
        if(list->items[i].val){
            char plain[512];
            format_unmarked(list->items[i].val, plain, (int)sizeof(plain));
            printf("(%s)", plain);
        }
        if(list->items[i].redir_fd >= 0){
            printf("[fd=%d]", list->items[i].redir_fd);
        }
        puts("");
    }
}

void free_tokens(struct TokenList *list){
    if(!list) return;
    for(int i = 0; i < list->count; i++){
        free(list->items[i].val);
        free(list->items[i].heredoc_body);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}