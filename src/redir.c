/* redir.c - перенаправления ввода-вывода, heredoc и here-string */
#include "redir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#define FILE_CREATE_MODE  0666
#define INIT_EXP_CAP      32

struct ExpBuf {
    char *data;
    size_t len;
    size_t cap;
};

static void eb_init(struct ExpBuf *eb){
    eb->cap = INIT_EXP_CAP;
    eb->len = 0;
    eb->data = (char*)malloc(eb->cap);
    if(!eb->data){
        perror("mysh: malloc");
        exit(EXIT_ERR);
    }
    eb->data[0] = '\0';
}

static void eb_push(struct ExpBuf *eb, char c){
    if(eb->len + 2 > eb->cap){
        eb->cap *= 2;
        eb->data = (char*)realloc(eb->data, eb->cap);
        if(!eb->data){
            perror("mysh: realloc");
            exit(EXIT_ERR);
        }
    }
    eb->data[eb->len++] = c;
    eb->data[eb->len] = '\0';
}

static void eb_append(struct ExpBuf *eb, const char *s){
    if(!s) return;
    while(*s) eb_push(eb, *s++);
}

char* expand_word(const struct ShellCtx *ctx, const char *src){
    struct ExpBuf eb;
    eb_init(&eb);
    if(!src) return eb.data;

    for(size_t i = 0; src[i]; ){
        if(src[i] == EXP_MARK){
            char nxt = src[i + 1];
            if(nxt == EXP_MARK){
                eb_push(&eb, EXP_MARK);
                i += 2;
            } else if(nxt == '?'){
                char num[32];
                snprintf(num, sizeof(num), "%d", ctx->last_status);
                eb_append(&eb, num);
                i += 2;
            } else if(nxt == '$'){
                char num[32];
                snprintf(num, sizeof(num), "%d", (int)ctx->root_pid);
                eb_append(&eb, num);
                i += 2;
            } else if(nxt == '{'){
                i += 2;
                size_t start = i;
                while(src[i] && src[i] != '}') i++;
                size_t vlen = i - start;
                if(vlen == 1 && src[start] == '?'){
                    char num[32];
                    snprintf(num, sizeof(num), "%d", ctx->last_status);
                    eb_append(&eb, num);
                } else if(vlen == 1 && src[start] == '$'){
                    char num[32];
                    snprintf(num, sizeof(num), "%d", (int)ctx->root_pid);
                    eb_append(&eb, num);
                } else if(vlen > 0){
                    char *name = (char*)malloc(vlen + 1);
                    if(name){
                        memcpy(name, src + start, vlen);
                        name[vlen] = '\0';
                        const char *val = getenv(name);
                        if(val) eb_append(&eb, val);
                        free(name);
                    }
                }
                if(src[i] == '}') i++;
            } else {
                i++;
            }
        } else {
            eb_push(&eb, src[i++]);
        }
    }
    return eb.data;
}

char* expand_heredoc_body(const struct ShellCtx *ctx, const char *src){
    struct ExpBuf eb;
    eb_init(&eb);
    if(!src) return eb.data;

    for(size_t i = 0; src[i]; ){
        if(src[i] == '\\'){
            char nxt = src[i + 1];
            if(nxt == '$' || nxt == '\\'){
                eb_push(&eb, nxt);
                i += 2;
            } else if(nxt == '\n'){
                i += 2;
            } else {
                eb_push(&eb, src[i++]);
            }
        } else if(src[i] == '$'){
            char nxt = src[i + 1];
            if(nxt == '?'){
                char num[32];
                snprintf(num, sizeof(num), "%d", ctx->last_status);
                eb_append(&eb, num);
                i += 2;
            } else if(nxt == '$'){
                char num[32];
                snprintf(num, sizeof(num), "%d", (int)ctx->root_pid);
                eb_append(&eb, num);
                i += 2;
            } else if(nxt == '{'){
                size_t j = i + 2;
                while(src[j] && src[j] != '}') j++;
                if(src[j] == '}'){
                    size_t vlen = j - (i + 2);
                    if(vlen == 1 && src[i + 2] == '?'){
                        char num[32];
                        snprintf(num, sizeof(num), "%d", ctx->last_status);
                        eb_append(&eb, num);
                    } else if(vlen == 1 && src[i + 2] == '$'){
                        char num[32];
                        snprintf(num, sizeof(num), "%d", (int)ctx->root_pid);
                        eb_append(&eb, num);
                    } else if(vlen > 0){
                        char *name = (char*)malloc(vlen + 1);
                        if(name){
                            memcpy(name, src + i + 2, vlen);
                            name[vlen] = '\0';
                            const char *val = getenv(name);
                            if(val) eb_append(&eb, val);
                            free(name);
                        }
                    }
                    i = j + 1;
                } else {
                    eb_push(&eb, src[i++]);
                }
            } else if(isalpha((unsigned char)nxt) || nxt == '_'){
                size_t j = i + 1;
                while(isalnum((unsigned char)src[j]) || src[j] == '_') j++;
                size_t vlen = j - (i + 1);
                char *name = (char*)malloc(vlen + 1);
                if(name){
                    memcpy(name, src + i + 1, vlen);
                    name[vlen] = '\0';
                    const char *val = getenv(name);
                    if(val) eb_append(&eb, val);
                    free(name);
                }
                i = j;
            } else {
                eb_push(&eb, src[i++]);
            }
        } else {
            eb_push(&eb, src[i++]);
        }
    }
    return eb.data;
}

static int open_retry(const char *path, int flags, mode_t mode){
    int fd;
    while((fd = open(path, flags, mode)) == -1 && errno == EINTR){
    }
    return fd;
}

static int dup2_retry(int oldfd, int newfd){
    int r;
    while((r = dup2(oldfd, newfd)) == -1 && errno == EINTR){
    }
    return r;
}

int safe_pipe(int pfd[2]){
    if(pipe(pfd) == -1) return -1;
    for(int k = 0; k < 2; k++){
        if(pfd[k] < PIPE_MIN_FD){
            int nf = fcntl(pfd[k], F_DUPFD, PIPE_MIN_FD);
            if(nf == -1){
                close(pfd[0]);
                close(pfd[1]);
                return -1;
            }
            close(pfd[k]);
            pfd[k] = nf;
        }
    }
    return 0;
}

static int write_all(int fd, const char *data, size_t len){
    size_t off = 0;
    while(off < len){
        ssize_t w = write(fd, data + off, len - off);
        if(w == -1){
            if(errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int create_mem_fd(const char *data, size_t len){
    char tmpl[] = "/tmp/mysh_hd_XXXXXX";
    int fd = mkstemp(tmpl);
    if(fd != -1){
        unlink(tmpl);
        if(len > 0 && write_all(fd, data, len) == -1){
            close(fd);
            return -1;
        }
        if(lseek(fd, 0, SEEK_SET) == -1){
            close(fd);
            return -1;
        }
        return fd;
    }

    int pfd[2];
    if(safe_pipe(pfd) == -1) return -1;
    if(len > 0 && write_all(pfd[1], data, len) == -1){
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    close(pfd[1]);
    return pfd[0];
}

int redirect_devnull_stdin(void){
    int fd = open_retry("/dev/null", O_RDONLY, 0);
    if(fd == -1) return -1;
    if(fd != STDIN_FILENO){
        if(dup2_retry(fd, STDIN_FILENO) == -1){
            close(fd);
            return -1;
        }
        close(fd);
    }
    return 0;
}

static int all_digits_str(const char *s){
    if(!s || !s[0]) return 0;
    for(size_t i = 0; s[i]; i++){
        if(!isdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int dup_fd_to(int src_fd, int target_fd){
    if(src_fd == target_fd) return 0;
    if(dup2_retry(src_fd, target_fd) == -1){
        perror("mysh: dup2");
        return -1;
    }
    close(src_fd);
    return 0;
}

int apply_redirs(const struct ShellCtx *ctx, const struct Redir *redirs, int count){
    for(int i = 0; i < count; i++){
        const struct Redir *r = &redirs[i];
        int target = r->fd;

        if(r->type == R_IN || r->type == R_OUT || r->type == R_APP || r->type == R_BOTH){
            char *path = expand_word(ctx, r->file);
            int fd = -1;
            if(r->type == R_IN){
                fd = open_retry(path, O_RDONLY, 0);
            } else if(r->type == R_OUT || r->type == R_BOTH){
                fd = open_retry(path, O_WRONLY | O_CREAT | O_TRUNC, FILE_CREATE_MODE);
            } else {
                fd = open_retry(path, O_WRONLY | O_CREAT | O_APPEND, FILE_CREATE_MODE);
            }
            if(fd == -1){
                fprintf(stderr, "mysh: %s: %s\n", path, strerror(errno));
                free(path);
                return -1;
            }
            free(path);
            if(r->type == R_BOTH){
                if(fd != STDOUT_FILENO && dup2_retry(fd, STDOUT_FILENO) == -1){
                    perror("mysh: dup2");
                    close(fd);
                    return -1;
                }
                if(fd != STDERR_FILENO && dup2_retry(fd, STDERR_FILENO) == -1){
                    perror("mysh: dup2");
                    if(fd != STDOUT_FILENO) close(fd);
                    return -1;
                }
                if(fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
            } else {
                if(dup_fd_to(fd, target) == -1){
                    close(fd);
                    return -1;
                }
            }
        } else if(r->type == R_DUP_IN || r->type == R_DUP_OUT){
            char *arg = expand_word(ctx, r->file);
            if(strcmp(arg, "-") == 0){
                close(target);
                free(arg);
            } else if(all_digits_str(arg)){
                int src_fd = atoi(arg);
                free(arg);
                if(src_fd == target){
                    if(fcntl(src_fd, F_GETFD) == -1){
                        fprintf(stderr, "mysh: %d: %s\n", src_fd, strerror(errno));
                        return -1;
                    }
                } else if(dup2_retry(src_fd, target) == -1){
                    fprintf(stderr, "mysh: %d: %s\n", src_fd, strerror(errno));
                    return -1;
                }
            } else if(r->type == R_DUP_OUT && target == STDOUT_FILENO){
                int fd = open_retry(arg, O_WRONLY | O_CREAT | O_TRUNC, FILE_CREATE_MODE);
                if(fd == -1){
                    fprintf(stderr, "mysh: %s: %s\n", arg, strerror(errno));
                    free(arg);
                    return -1;
                }
                free(arg);
                if(fd != STDOUT_FILENO && dup2_retry(fd, STDOUT_FILENO) == -1){
                    perror("mysh: dup2");
                    close(fd);
                    return -1;
                }
                if(fd != STDERR_FILENO && dup2_retry(fd, STDERR_FILENO) == -1){
                    perror("mysh: dup2");
                    if(fd != STDOUT_FILENO) close(fd);
                    return -1;
                }
                if(fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
            } else {
                fprintf(stderr, "mysh: %s: недопустимый дескриптор\n", arg);
                free(arg);
                return -1;
            }
        } else if(r->type == R_HERESTR){
            char *word = expand_word(ctx, r->file);
            size_t wlen = strlen(word);
            char *buf = (char*)malloc(wlen + 2);
            if(!buf){
                free(word);
                perror("mysh: malloc");
                return -1;
            }
            memcpy(buf, word, wlen);
            buf[wlen] = '\n';
            buf[wlen + 1] = '\0';
            free(word);

            int fd = create_mem_fd(buf, wlen + 1);
            free(buf);
            if(fd == -1){
                perror("mysh: here-string");
                return -1;
            }
            if(dup_fd_to(fd, target) == -1){
                close(fd);
                return -1;
            }
        } else if(r->type == R_HEREDOC || r->type == R_HEREDOC_STRIP){
            const char *raw = r->body ? r->body : "";
            char *expanded = r->quoted ? NULL : expand_heredoc_body(ctx, raw);
            const char *data = expanded ? expanded : raw;
            int fd = create_mem_fd(data, strlen(data));
            free(expanded);
            if(fd == -1){
                perror("mysh: heredoc");
                return -1;
            }
            if(dup_fd_to(fd, target) == -1){
                close(fd);
                return -1;
            }
        }
    }
    return 0;
}

static int save_one_fd(struct SavedFds *s, int fd, int min_dup){
    for(int i = 0; i < s->count; i++){
        if(s->items[i].orig_fd == fd) return 0;
    }
    s->items = (struct SavedFdEntry*)realloc(s->items, sizeof(struct SavedFdEntry) * (size_t)(s->count + 1));
    if(!s->items){
        perror("mysh: realloc");
        exit(EXIT_ERR);
    }
    int d = fcntl(fd, F_DUPFD_CLOEXEC, min_dup);
    if(d == -1){
        if(errno == EBADF){
            s->items[s->count].orig_fd = fd;
            s->items[s->count].saved_fd = -1;
            s->items[s->count].was_closed = 1;
            s->count++;
            return 0;
        }
        return -1;
    }
    s->items[s->count].orig_fd = fd;
    s->items[s->count].saved_fd = d;
    s->items[s->count].was_closed = 0;
    s->count++;
    return 0;
}

void restore_fds(struct SavedFds *s){
    for(int i = s->count - 1; i >= 0; i--){
        if(s->items[i].saved_fd != -1){
            dup2_retry(s->items[i].saved_fd, s->items[i].orig_fd);
            close(s->items[i].saved_fd);
        } else if(s->items[i].was_closed){
            close(s->items[i].orig_fd);
        }
    }
    free(s->items);
    s->items = NULL;
    s->count = 0;
}

int save_redir_fds(struct SavedFds *s, const struct Redir *redirs, int count){
    s->items = NULL;
    s->count = 0;
    int min_dup = FD_SAVE_MIN_FD;
    for(int i = 0; i < count; i++){
        if(redirs[i].fd + 10 > min_dup) min_dup = redirs[i].fd + 10;
    }
    for(int i = 0; i < count; i++){
        if(save_one_fd(s, redirs[i].fd, min_dup) == -1){
            restore_fds(s);
            return -1;
        }
        if(redirs[i].type == R_BOTH || (redirs[i].type == R_DUP_OUT && redirs[i].fd == STDOUT_FILENO)){
            if(save_one_fd(s, STDERR_FILENO, min_dup) == -1){
                restore_fds(s);
                return -1;
            }
        }
    }
    return 0;
}