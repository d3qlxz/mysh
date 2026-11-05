#include "parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define MAX_PARSE_DEPTH 256

struct Parser {
    const struct TokenList *tl;
    int pos;
    int depth;
    int err;
    char err_msg[256];
};

static void* xcalloc(size_t n, size_t sz){
    void *p = calloc(n, sz);
    if(!p){
        perror("mysh: calloc");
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
    char *p = (char*)xcalloc(len, 1);
    memcpy(p, s, len);
    return p;
}

static void set_parse_err(struct Parser *p, const char *msg){
    if(!p->err){
        p->err = 1;
        snprintf(p->err_msg, sizeof(p->err_msg), "%s", msg);
    }
}

static struct Node* new_node(enum NodeType t){
    struct Node *n = (struct Node*)xcalloc(1, sizeof(struct Node));
    n->type = t;
    return n;
}

static struct Token cur(struct Parser *p){
    return p->tl->items[p->pos];
}

static int is_redir(enum TokType t){
    if(t == TOK_REDIR_IN || t == TOK_REDIR_OUT) return 1;
    if(t == TOK_REDIR_APP) return 1;
    return 0;
}

static int is_pipe_rhs_invalid(enum TokType t){
    if(t == TOK_EOF || t == TOK_SEMI) return 1;
    if(t == TOK_BG || t == TOK_RPAREN) return 1;
    if(t == TOK_PIPE || t == TOK_AND) return 1;
    if(t == TOK_OR) return 1;
    return 0;
}

static int is_andor_rhs_invalid(enum TokType t){
    if(t == TOK_EOF || t == TOK_SEMI) return 1;
    if(t == TOK_BG || t == TOK_RPAREN) return 1;
    if(t == TOK_PIPE || t == TOK_AND) return 1;
    if(t == TOK_OR) return 1;
    return 0;
}

static int is_unsupported_keyword(const char *w){
    const char *kw[] = {
        "if", "then", "elif", "else", "fi",
        "for", "in", "while", "until", "do", "done",
        "case", "esac", "select", "function",
        "{", "}", "[[", "]]", "!",
        "export", "set", "unset", "alias", "trap", NULL
    };
    for(int i = 0; kw[i] != NULL; i++){
        if(strcmp(w, kw[i]) == 0) return 1;
    }
    return 0;
}

static int parse_redir(struct Parser *p, struct Node *n){
    enum TokType t = cur(p).type;
    p->pos++;
    if(cur(p).type != TOK_WORD){
        set_parse_err(p, "ожидалось имя файла после оператора перенаправления");
        return -1;
    }
    if(strncmp(cur(p).val, "/dev/tcp/", 9) == 0 || strncmp(cur(p).val, "/dev/udp/", 9) == 0){
        set_parse_err(p, "пути /dev/tcp и /dev/udp не входят в базу");
        return -1;
    }

    n->redirs = (struct Redir*)xrealloc(n->redirs, sizeof(struct Redir) * (size_t)(n->redir_cnt + 1));
    if(t == TOK_REDIR_IN) n->redirs[n->redir_cnt].type = R_IN;
    else if(t == TOK_REDIR_OUT) n->redirs[n->redir_cnt].type = R_OUT;
    else n->redirs[n->redir_cnt].type = R_APP;
    n->redirs[n->redir_cnt].file = xstrdup(cur(p).val);
    n->redir_cnt++;
    p->pos++;
    return 0;
}

static struct Node* parse_list(struct Parser *p);

static struct Node* parse_command(struct Parser *p){
    if(p->depth > MAX_PARSE_DEPTH){
        set_parse_err(p, "превышена максимальная глубина вложенности скобок");
        return NULL;
    }

    if(cur(p).type == TOK_LPAREN){
        p->pos++;
        p->depth++;
        if(cur(p).type == TOK_RPAREN){
            p->depth--;
            set_parse_err(p, "пустая подоболочка '()' не допускается");
            return NULL;
        }
        struct Node *sub = new_node(NODE_SUBSHELL);
        sub->child = parse_list(p);
        p->depth--;

        if(p->err || !sub->child){
            free_ast(sub);
            return NULL;
        }
        if(cur(p).type != TOK_RPAREN){
            set_parse_err(p, "ожидалась закрывающая скобка ')'");
            free_ast(sub);
            return NULL;
        }
        p->pos++;

        while(is_redir(cur(p).type)){
            if(parse_redir(p, sub) == -1){
                free_ast(sub);
                return NULL;
            }
        }
        if(cur(p).type == TOK_WORD || cur(p).type == TOK_LPAREN){
            set_parse_err(p, "неожиданная лексема после закрывающей скобки ')'");
            free_ast(sub);
            return NULL;
        }
        return sub;
    }

    struct Node *sim = new_node(NODE_SIMPLE);
    while(cur(p).type == TOK_WORD || is_redir(cur(p).type)){
        if(is_redir(cur(p).type)){
            if(parse_redir(p, sim) == -1){
                free_ast(sim);
                return NULL;
            }
        } else {
            if(sim->argc == 0){
                if(!cur(p).was_quoted && is_unsupported_keyword(cur(p).val)){
                    set_parse_err(p, "управляющая конструкция или команда не входит в базу");
                    free_ast(sim);
                    return NULL;
                }
                if(cur(p).is_assign){
                    set_parse_err(p, "присваивание переменных ИМЯ=значение не входит в базу");
                    free_ast(sim);
                    return NULL;
                }
            }
            sim->argv = (char**)xrealloc(sim->argv, sizeof(char*) * (size_t)(sim->argc + 2));
            sim->argv[sim->argc] = xstrdup(cur(p).val);
            sim->argc++;
            sim->argv[sim->argc] = NULL;
            p->pos++;
        }
    }

    if(cur(p).type == TOK_LPAREN){
        set_parse_err(p, "неожиданная скобка '(' внутри простой команды");
        free_ast(sim);
        return NULL;
    }

    if(sim->argc == 0){
        if(sim->redir_cnt > 0){
            set_parse_err(p, "простая команда обязана содержать хотя бы одно слово");
        } else {
            set_parse_err(p, "ожидалась команда");
        }
        free_ast(sim);
        return NULL;
    }
    return sim;
}

static struct Node* parse_pipeline(struct Parser *p){
    struct Node *first = parse_command(p);
    if(p->err || !first) return NULL;

    if(cur(p).type != TOK_PIPE) return first;

    struct Node *pipe_n = new_node(NODE_PIPE);
    pipe_n->cmds = (struct Node**)xcalloc(2, sizeof(struct Node*));
    pipe_n->cmds[pipe_n->cmd_cnt++] = first;

    while(cur(p).type == TOK_PIPE){
        p->pos++;
        if(is_pipe_rhs_invalid(cur(p).type)){
            set_parse_err(p, "ожидалась команда после оператора '|'");
            free_ast(pipe_n);
            return NULL;
        }
        struct Node *next = parse_command(p);
        if(p->err || !next){
            free_ast(pipe_n);
            return NULL;
        }
        pipe_n->cmds = (struct Node**)xrealloc(pipe_n->cmds, sizeof(struct Node*) * (size_t)(pipe_n->cmd_cnt + 1));
        pipe_n->cmds[pipe_n->cmd_cnt++] = next;
    }
    return pipe_n;
}

static struct Node* parse_and_or(struct Parser *p){
    struct Node *left = parse_pipeline(p);
    if(p->err || !left) return NULL;

    while(cur(p).type == TOK_AND || cur(p).type == TOK_OR){
        int op = cur(p).type;
        p->pos++;
        if(is_andor_rhs_invalid(cur(p).type)){
            set_parse_err(p, "ожидалась команда после оператора '&&' или '||'");
            free_ast(left);
            return NULL;
        }
        struct Node *right = parse_pipeline(p);
        if(p->err || !right){
            free_ast(left);
            return NULL;
        }
        struct Node *ao = new_node(NODE_AND_OR);
        ao->left = left;
        ao->right = right;
        ao->op = op;
        left = ao;
    }
    return left;
}

static struct Node* parse_list(struct Parser *p){
    struct Node *first = parse_and_or(p);
    if(p->err || !first) return NULL;

    if(cur(p).type != TOK_SEMI && cur(p).type != TOK_BG){
        return first;
    }

    struct Node *ln = new_node(NODE_LIST);
    struct Node *cur_item = first;

    while(1){
        int is_bg = 0;
        if(cur(p).type == TOK_SEMI || cur(p).type == TOK_BG){
            is_bg = (cur(p).type == TOK_BG);
            p->pos++;
        }
        ln->items = (struct ListItem*)xrealloc(ln->items, sizeof(struct ListItem) * (size_t)(ln->item_cnt + 1));
        ln->items[ln->item_cnt].cmd = cur_item;
        ln->items[ln->item_cnt].bg = is_bg;
        ln->item_cnt++;

        if(cur(p).type == TOK_EOF || cur(p).type == TOK_RPAREN){
            break;
        }
        if(cur(p).type == TOK_SEMI || cur(p).type == TOK_BG){
            set_parse_err(p, "пустой элемент списка перед ';' или '&'");
            free_ast(ln);
            return NULL;
        }

        cur_item = parse_and_or(p);
        if(p->err || !cur_item){
            free_ast(ln);
            return NULL;
        }
        if(cur(p).type != TOK_SEMI && cur(p).type != TOK_BG){
            ln->items = (struct ListItem*)xrealloc(ln->items, sizeof(struct ListItem) * (size_t)(ln->item_cnt + 1));
            ln->items[ln->item_cnt].cmd = cur_item;
            ln->items[ln->item_cnt].bg = 0;
            ln->item_cnt++;
            break;
        }
    }
    return ln;
}

struct Node* parse_tokens(const struct TokenList *tl, int *err){
    if(err) *err = 0;
    if(!tl || tl->count == 0) return NULL;
    if(tl->count == 1 && tl->items[0].type == TOK_EOF) return NULL;

    struct Parser p;
    memset(&p, 0, sizeof(p));
    p.tl = tl;

    struct Node *root = parse_list(&p);
    if(p.err || cur(&p).type != TOK_EOF){
        if(!p.err && cur(&p).type == TOK_RPAREN){
            set_parse_err(&p, "лишняя закрывающая скобка ')'");
        } else if(!p.err){
            set_parse_err(&p, "неожиданная лексема в конце команды");
        }
        fprintf(stderr, "mysh: syntax: %s\n", p.err_msg);
        free_ast(root);
        if(err) *err = 2;
        return NULL;
    }
    return root;
}

static const char* redir_str(enum RedirType t){
    if(t == R_IN) return "<";
    if(t == R_OUT) return ">";
    return ">>";
}

void dump_ast(const struct Node *n, int depth){
    if(!n) return;
    for(int i = 0; i < depth; i++) printf("  ");
    if(n->type == NODE_SIMPLE){
        printf("SIMPLE:");
        for(int i = 0; i < n->argc; i++) printf(" '%s'", n->argv[i]);
        for(int i = 0; i < n->redir_cnt; i++){
            printf(" [redir %s '%s']", redir_str(n->redirs[i].type), n->redirs[i].file);
        }
        puts("");
    } else if(n->type == NODE_SUBSHELL){
        printf("SUBSHELL:");
        for(int i = 0; i < n->redir_cnt; i++){
            printf(" [redir %s '%s']", redir_str(n->redirs[i].type), n->redirs[i].file);
        }
        puts("");
        dump_ast(n->child, depth + 1);
    } else if(n->type == NODE_PIPE){
        puts("PIPELINE:");
        for(int i = 0; i < n->cmd_cnt; i++) dump_ast(n->cmds[i], depth + 1);
    } else if(n->type == NODE_AND_OR){
        printf("AND_OR (%s):\n", n->op == TOK_AND ? "&&" : "||");
        dump_ast(n->left, depth + 1);
        dump_ast(n->right, depth + 1);
    } else if(n->type == NODE_LIST){
        puts("LIST:");
        for(int i = 0; i < n->item_cnt; i++){
            for(int k = 0; k <= depth; k++) printf("  ");
            printf("ITEM (%s):\n", n->items[i].bg ? "&" : ";");
            dump_ast(n->items[i].cmd, depth + 2);
        }
    }
}

void free_ast(struct Node *n){
    if(!n) return;
    for(int i = 0; i < n->argc; i++) free(n->argv[i]);
    free(n->argv);
    for(int i = 0; i < n->redir_cnt; i++) free(n->redirs[i].file);
    free(n->redirs);
    free_ast(n->child);
    for(int i = 0; i < n->cmd_cnt; i++) free_ast(n->cmds[i]);
    free(n->cmds);
    free_ast(n->left);
    free_ast(n->right);
    for(int i = 0; i < n->item_cnt; i++) free_ast(n->items[i].cmd);
    free(n->items);
    free(n);
}