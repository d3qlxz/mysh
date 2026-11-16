/* term.c - редактор строки (termios), история, Tab-дополнение */
#include "term.h"
#include <termios.h>
#include <unistd.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <signal.h>
#include <errno.h>

#define KEY_EOT           4
#define KEY_BS            '\b'
#define KEY_TAB           '\t'
#define KEY_ESC           '\033'
#define KEY_PRINT_MIN     32
#define KEY_DEL           127
#define DSR_TIMEOUT_MS    50
#define ESC_TIMEOUT_MS    25
#define TAB_PREF_MAX      256
#define TAB_PATH_MAX      1024

static volatile sig_atomic_t got_sigint = 0;
static volatile sig_atomic_t got_sigterm = 0;

static void sigint_handler(int sig){
    (void)sig;
    int saved = errno;
    got_sigint = 1;
    errno = saved;
}

static void sigterm_handler(int sig){
    (void)sig;
    int saved = errno;
    got_sigterm = 1;
    errno = saved;
}

static char* term_strdup(const char *s){
    size_t len = strlen(s) + 1;
    char *p = (char*)malloc(len);
    if(!p){
        perror("mysh: malloc");
        exit(EXIT_ERR);
    }
    memcpy(p, s, len);
    return p;
}

void init_terminal_signals(int interactive){
    if(!interactive) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);
    sigaction(SIGTTIN, &sa, NULL);
    sigaction(SIGTTOU, &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);
}

void history_init(struct TermHistory *h){
    if(!h) return;
    memset(h, 0, sizeof(*h));
}

void history_add(struct TermHistory *h, const char *line){
    if(!h || !line || line[0] == '\0') return;
    if(strchr(line, '\n') != NULL) return;
    if(h->count > 0 && strcmp(h->items[h->count - 1], line) == 0) return;

    if(h->count < HIST_MAX){
        h->items[h->count++] = term_strdup(line);
    } else {
        free(h->items[0]);
        for(int i = 1; i < HIST_MAX; i++){
            h->items[i - 1] = h->items[i];
        }
        h->items[HIST_MAX - 1] = term_strdup(line);
    }
}

void history_free(struct TermHistory *h){
    if(!h) return;
    for(int i = 0; i < h->count; i++){
        free(h->items[i]);
        h->items[i] = NULL;
    }
    h->count = 0;
}

static int is_utf8_cont(unsigned char c){
    return (c & 0xC0) == 0x80;
}

static int utf8_cols(const char *s, int n){
    int cols = 0;
    for(int i = 0; i < n; i++){
        if(!is_utf8_cont((unsigned char)s[i])) cols++;
    }
    return cols;
}

static void redraw(const char *prompt, const char *buf, int len, int pos){
    printf("\r\033[K%s%s", prompt, buf);
    if(pos < len){
        int back = utf8_cols(buf + pos, len - pos);
        if(back > 0){
            printf("\033[%dD", back);
        }
    }
    fflush(stdout);
}

static int is_delim(char c){
    if(c == ' ' || c == '\t') return 1;
    if(c == '\n' || c == '|') return 1;
    if(c == '&' || c == ';') return 1;
    if(c == '(' || c == ')') return 1;
    if(c == '<' || c == '>') return 1;
    return 0;
}

static int is_tab_stop(char c){
    if(is_delim(c)) return 1;
    if(c == '\'' || c == '"') return 1;
    return 0;
}

static int check_line_incomplete(char *buf, int *len){
    int state = 0;
    int at_word_start = 1;
    int expect_cmd = 1;
    int paren_depth = 0;
    int trailing_cont_op = 0;

    for(int i = 0; i < *len; i++){
        char c = buf[i];
        if(state == 0){
            if(c == '#' && at_word_start){
                while(i < *len && buf[i] != '\n') i++;
                if(i < *len && buf[i] == '\n'){
                    at_word_start = 1;
                    if(!trailing_cont_op) expect_cmd = 1;
                }
                continue;
            }
            if(c == '\\'){
                if(i == *len - 1){
                    (*len)--;
                    buf[*len] = '\0';
                    return 1;
                }
                i++;
                at_word_start = 0;
                expect_cmd = 0;
                trailing_cont_op = 0;
            } else if(c == '\''){
                state = 1;
                at_word_start = 0;
                expect_cmd = 0;
                trailing_cont_op = 0;
            } else if(c == '"'){
                state = 2;
                at_word_start = 0;
                expect_cmd = 0;
                trailing_cont_op = 0;
            } else if(c == ' ' || c == '\t' || c == '\r'){
                at_word_start = 1;
            } else if(c == '\n'){
                at_word_start = 1;
                if(!trailing_cont_op) expect_cmd = 1;
            } else if(c == '|'){
                if(i + 1 < *len && buf[i + 1] == '|') i++;
                at_word_start = 1;
                expect_cmd = 1;
                trailing_cont_op = 1;
            } else if(c == '&'){
                if(i + 1 < *len && buf[i + 1] == '&'){
                    i++;
                    trailing_cont_op = 1;
                } else if(i + 1 < *len && buf[i + 1] == '>'){
                    i++;
                    trailing_cont_op = 0;
                } else {
                    trailing_cont_op = 0;
                }
                at_word_start = 1;
                expect_cmd = 1;
            } else if(c == ';'){
                at_word_start = 1;
                expect_cmd = 1;
                trailing_cont_op = 0;
            } else if(c == '('){
                if(expect_cmd) paren_depth++;
                at_word_start = 1;
                expect_cmd = 1;
                trailing_cont_op = 0;
            } else if(c == ')'){
                if(paren_depth > 0) paren_depth--;
                at_word_start = 1;
                expect_cmd = 0;
                trailing_cont_op = 0;
            } else if(c == '<' || c == '>'){
                at_word_start = 1;
                trailing_cont_op = 0;
            } else {
                at_word_start = 0;
                expect_cmd = 0;
                trailing_cont_op = 0;
            }
        } else if(state == 1){
            if(c == '\'') state = 0;
        } else if(state == 2){
            if(c == '\\'){
                if(i == *len - 1){
                    (*len)--;
                    buf[*len] = '\0';
                    return 1;
                }
                if(buf[i + 1] == '"' || buf[i + 1] == '\\' || buf[i + 1] == '$'){
                    i++;
                }
            } else if(c == '"'){
                state = 0;
            }
        }
    }

    if(state != 0) return 2;
    if(paren_depth > 0) return 2;
    if(trailing_cont_op) return 2;
    return 0;
}

static int cmp_str_ptr(const void *a, const void *b){
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int is_dir_entry(const char *dir_path, const char *name){
    char full_path[TAB_PATH_MAX];
    if(strcmp(dir_path, "/") == 0){
        snprintf(full_path, sizeof(full_path), "/%s", name);
    } else {
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, name);
    }
    struct stat st;
    return (stat(full_path, &st) == 0 && S_ISDIR(st.st_mode));
}

static void handle_tab(char *buf, int *len, int *pos, int limit){
    int start = *pos;
    while(start > 0 && !is_tab_stop(buf[start - 1])){
        start--;
    }
    int plen = *pos - start;
    if(plen < 0 || plen >= TAB_PREF_MAX - 1) return;

    char pref[TAB_PREF_MAX];
    memcpy(pref, buf + start, (size_t)plen);
    pref[plen] = '\0';

    char dir_path[TAB_PREF_MAX] = ".";
    const char *file_pref = pref;
    const char *slash = strrchr(pref, '/');
    if(slash != NULL){
        int dlen = (int)(slash - pref);
        if(dlen == 0){
            strcpy(dir_path, "/");
        } else {
            memcpy(dir_path, pref, (size_t)dlen);
            dir_path[dlen] = '\0';
        }
        file_pref = slash + 1;
    }
    size_t fplen = strlen(file_pref);

    DIR *d = opendir(dir_path);
    if(d == NULL) return;

    char **matches = NULL;
    int mcnt = 0;
    int mcap = 0;

    struct dirent *e;
    while((e = readdir(d)) != NULL){
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(e->d_name[0] == '.' && file_pref[0] != '.') continue;
        if(strncmp(e->d_name, file_pref, fplen) == 0){
            if(mcnt >= mcap){
                int ncap = (mcap == 0) ? 16 : mcap * 2;
                char **tmp = (char**)realloc(matches, sizeof(char*) * (size_t)ncap);
                if(!tmp) break;
                matches = tmp;
                mcap = ncap;
            }
            matches[mcnt++] = term_strdup(e->d_name);
        }
    }
    closedir(d);

    if(mcnt == 0){
        free(matches);
        return;
    }

    if(mcnt == 1){
        const char *add = matches[0] + fplen;
        int alen = (int)strlen(add);
        if(*len + alen + 2 < limit){
            memmove(buf + *pos + alen, buf + *pos, (size_t)(*len - *pos + 1));
            memcpy(buf + *pos, add, (size_t)alen);
            *len += alen;
            *pos += alen;

            if(is_dir_entry(dir_path, matches[0])){
                memmove(buf + *pos + 1, buf + *pos, (size_t)(*len - *pos + 1));
                buf[*pos] = '/';
                (*len)++;
                (*pos)++;
            }
        }
    } else {
        qsort(matches, (size_t)mcnt, sizeof(char*), cmp_str_ptr);

        size_t lcp = strlen(matches[0]);
        for(int i = 1; i < mcnt; i++){
            size_t k = 0;
            while(k < lcp && matches[i][k] == matches[0][k]) k++;
            lcp = k;
        }

        if(lcp > fplen){
            int alen = (int)(lcp - fplen);
            if(*len + alen + 1 < limit){
                memmove(buf + *pos + alen, buf + *pos, (size_t)(*len - *pos + 1));
                memcpy(buf + *pos, matches[0] + fplen, (size_t)alen);
                *len += alen;
                *pos += alen;
            }
        }

        putchar('\n');
        for(int i = 0; i < mcnt; i++){
            printf("%s%s%s", matches[i],
                   is_dir_entry(dir_path, matches[i]) ? "/" : "",
                   (i + 1 < mcnt) ? "  " : "\n");
        }
        fflush(stdout);
    }

    for(int i = 0; i < mcnt; i++){
        free(matches[i]);
    }
    free(matches);
}

static int read_byte_timeout(char *out, int timeout_ms){
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    int r;
    while((r = poll(&pfd, 1, timeout_ms)) == -1 && errno == EINTR){
    }
    if(r <= 0) return 0;
    ssize_t n;
    while((n = read(STDIN_FILENO, out, 1)) == -1 && errno == EINTR){
    }
    return (n == 1) ? 1 : 0;
}

static void ensure_cursor_bol(char *prebuf, int *prelen, int premax){
    if(!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return;

    const char *dsr = "\033[6n";
    ssize_t wr = write(STDOUT_FILENO, dsr, 4);
    if(wr != 4) return;

    char ch = 0;
    int state = 0;
    int col = 0;
    int steps = 0;

    while(steps < 64 && read_byte_timeout(&ch, DSR_TIMEOUT_MS)){
        steps++;
        if(state == 0){
            if(ch == KEY_ESC){
                state = 1;
            } else if(*prelen < premax){
                prebuf[(*prelen)++] = ch;
            }
        } else if(state == 1){
            if(ch == '['){
                state = 2;
            } else {
                if(*prelen < premax) prebuf[(*prelen)++] = KEY_ESC;
                if(*prelen < premax) prebuf[(*prelen)++] = ch;
                state = 0;
            }
        } else if(state == 2){
            if(ch >= '0' && ch <= '9'){
                continue;
            } else if(ch == ';'){
                col = 0;
                state = 3;
            } else {
                break;
            }
        } else if(state == 3){
            if(ch >= '0' && ch <= '9'){
                col = col * 10 + (ch - '0');
            } else if(ch == 'R'){
                if(col > 1){
                    ssize_t nl = write(STDOUT_FILENO, "\n", 1);
                    (void)nl;
                }
                break;
            } else {
                break;
            }
        }
    }
}

static void handle_escape_seq(const struct TermHistory *h, const char *prompt,
                              char *buf, int *len, int *pos, int *h_idx, int avail){
    char s0 = 0;
    if(!read_byte_timeout(&s0, ESC_TIMEOUT_MS)) return;

    if(s0 == 'O'){
        char s1 = 0;
        if(!read_byte_timeout(&s1, ESC_TIMEOUT_MS)) return;
        if(s1 == 'H'){
            *pos = 0;
            redraw(prompt, buf, *len, *pos);
        } else if(s1 == 'F'){
            *pos = *len;
            redraw(prompt, buf, *len, *pos);
        }
        return;
    }

    if(s0 != '[') return;

    char seq[16] = {0};
    int slen = 0;
    while(slen < 15){
        char ch = 0;
        if(!read_byte_timeout(&ch, ESC_TIMEOUT_MS)) break;
        seq[slen++] = ch;
        if((unsigned char)ch >= 0x40 && (unsigned char)ch <= 0x7E) break;
    }
    if(slen == 0) return;

    char final = seq[slen - 1];
    if(slen == 1){
        if(final == 'A' && h){
            if(*h_idx > 0 && avail > 1){
                (*h_idx)--;
                snprintf(buf, (size_t)avail, "%s", h->items[*h_idx]);
                *len = (int)strlen(buf);
                *pos = *len;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(final == 'B' && h){
            if(*h_idx < h->count - 1 && avail > 1){
                (*h_idx)++;
                snprintf(buf, (size_t)avail, "%s", h->items[*h_idx]);
                *len = (int)strlen(buf);
                *pos = *len;
                redraw(prompt, buf, *len, *pos);
            } else if(*h_idx == h->count - 1){
                *h_idx = h->count;
                buf[0] = '\0';
                *len = 0;
                *pos = 0;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(final == 'C'){
            if(*pos < *len){
                (*pos)++;
                while(*pos < *len && is_utf8_cont((unsigned char)buf[*pos])) (*pos)++;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(final == 'D'){
            if(*pos > 0){
                (*pos)--;
                while(*pos > 0 && is_utf8_cont((unsigned char)buf[*pos])) (*pos)--;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(final == 'H'){
            *pos = 0;
            redraw(prompt, buf, *len, *pos);
        } else if(final == 'F'){
            *pos = *len;
            redraw(prompt, buf, *len, *pos);
        }
    } else if(slen == 2 && final == '~'){
        if(seq[0] == '3'){
            if(*pos < *len){
                int next = *pos + 1;
                while(next < *len && is_utf8_cont((unsigned char)buf[next])) next++;
                int d = next - *pos;
                memmove(buf + *pos, buf + next, (size_t)(*len - next + 1));
                *len -= d;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(seq[0] == '1' || seq[0] == '7'){
            *pos = 0;
            redraw(prompt, buf, *len, *pos);
        } else if(seq[0] == '4' || seq[0] == '8'){
            *pos = *len;
            redraw(prompt, buf, *len, *pos);
        }
    }
}

int read_heredoc_line(char *out, int max_len, int interactive, const char *prompt){
    if(!out || max_len <= 1) return -1;
    out[0] = '\0';
    int limit = (max_len < LINE_MAX_LEN) ? max_len : LINE_MAX_LEN;

    if(!interactive){
        int i = 0;
        char c;
        while(1){
            ssize_t r = read(STDIN_FILENO, &c, 1);
            if(r == -1){
                if(errno == EINTR) continue;
                return -1;
            }
            if(r == 0){
                out[i] = '\0';
                return (i == 0) ? -1 : i;
            }
            if(c == '\0') return -2;
            if(c == '\n'){
                if(i > 0 && out[i - 1] == '\r') i--;
                out[i] = '\0';
                return i;
            }
            if(i >= limit - 1){
                fprintf(stderr, "mysh: heredoc: превышена максимальная длина строки\n");
                return -2;
            }
            out[i++] = c;
        }
    }

    struct sigaction sa_int, sa_term, sa_old_int, sa_old_term, sa_old_hup;
    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    sigaction(SIGINT, &sa_int, &sa_old_int);

    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = sigterm_handler;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, &sa_old_term);
    sigaction(SIGHUP, &sa_term, &sa_old_hup);

    got_sigint = 0;
    got_sigterm = 0;

    struct termios old, new_t;
    if(tcgetattr(STDIN_FILENO, &old) == -1){
        sigaction(SIGINT, &sa_old_int, NULL);
        sigaction(SIGTERM, &sa_old_term, NULL);
        sigaction(SIGHUP, &sa_old_hup, NULL);
        return -1;
    }
    new_t = old;
    new_t.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    new_t.c_cc[VMIN] = 1;
    new_t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &new_t);

    char buf[LINE_MAX_LEN] = {0};
    int len = 0;
    int pos = 0;
    int dummy_idx = 0;
    const char *p = prompt ? prompt : "> ";
    redraw(p, buf, len, pos);

    int ret = -1;
    char c;
    while(1){
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if(n == -1){
            if(errno == EINTR){
                if(got_sigint){
                    puts("^C");
                    ret = -2;
                    break;
                }
                if(got_sigterm){
                    ret = -1;
                    break;
                }
                continue;
            }
            ret = -1;
            break;
        }
        if(n == 0){
            if(len == 0){
                puts("");
                ret = -1;
            } else {
                putchar('\n');
                ret = len;
            }
            break;
        }
        if(c == KEY_EOT){
            if(len == 0){
                puts("");
                ret = -1;
                break;
            }
            continue;
        }
        if(c == '\n' || c == '\r'){
            putchar('\n');
            ret = len;
            break;
        }
        if(c == KEY_DEL || c == KEY_BS){
            if(pos > 0){
                int prev = pos - 1;
                while(prev > 0 && is_utf8_cont((unsigned char)buf[prev])) prev--;
                int d = pos - prev;
                memmove(buf + prev, buf + pos, (size_t)(len - pos + 1));
                pos = prev;
                len -= d;
                redraw(p, buf, len, pos);
            }
            continue;
        }
        if(c == KEY_ESC){
            handle_escape_seq(NULL, p, buf, &len, &pos, &dummy_idx, limit);
            continue;
        }
        if((c == KEY_TAB || (unsigned char)c >= KEY_PRINT_MIN) && len < limit - 1){
            memmove(buf + pos + 1, buf + pos, (size_t)(len - pos + 1));
            buf[pos] = c;
            pos++;
            len++;
            redraw(p, buf, len, pos);
        }
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    sigaction(SIGINT, &sa_old_int, NULL);
    sigaction(SIGTERM, &sa_old_term, NULL);
    sigaction(SIGHUP, &sa_old_hup, NULL);
    if(ret >= 0){
        snprintf(out, (size_t)max_len, "%s", buf);
    }
    return ret;
}

int read_command_line(struct TermHistory *h, char *out, int max_len, int interactive, const char *prompt){
    if(!out || max_len <= 1) return -1;
    out[0] = '\0';
    int limit = (max_len < LINE_MAX_LEN) ? max_len : LINE_MAX_LEN;

    if(!interactive){
        int i = 0;
        char c;
        while(1){
            ssize_t r = read(STDIN_FILENO, &c, 1);
            if(r == -1){
                if(errno == EINTR) continue;
                return -1;
            }
            if(r == 0){
                out[i] = '\0';
                return (i == 0) ? -1 : i;
            }
            if(c == '\0'){
                fprintf(stderr, "mysh: lexer: недопустимый нулевой байт во вводе\n");
                return -2;
            }
            if(c == '\n'){
                if(i > 0 && out[i - 1] == '\r') i--;
                out[i] = '\0';
                int cont = check_line_incomplete(out, &i);
                if(cont == 1) continue;
                if(cont == 2){
                    if(i >= limit - 1){
                        fprintf(stderr, "mysh: lexer: превышена максимальная длина строки\n");
                        return -2;
                    }
                    out[i++] = '\n';
                    out[i] = '\0';
                    continue;
                }
                break;
            }
            if(i >= limit - 1){
                fprintf(stderr, "mysh: lexer: превышена максимальная длина строки\n");
                return -2;
            }
            out[i++] = c;
        }
        out[i] = '\0';
        return i;
    }

    struct sigaction sa_int, sa_term, sa_old_int, sa_old_term, sa_old_hup;
    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    sigaction(SIGINT, &sa_int, &sa_old_int);

    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = sigterm_handler;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, &sa_old_term);
    sigaction(SIGHUP, &sa_term, &sa_old_hup);

    got_sigint = 0;
    got_sigterm = 0;

    struct termios old, new_t;
    if(tcgetattr(STDIN_FILENO, &old) == -1){
        sigaction(SIGINT, &sa_old_int, NULL);
        sigaction(SIGTERM, &sa_old_term, NULL);
        sigaction(SIGHUP, &sa_old_hup, NULL);
        return -1;
    }
    new_t = old;
    new_t.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    new_t.c_cc[VMIN] = 1;
    new_t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &new_t);

    char prebuf[64];
    int prelen = 0;
    int prepos = 0;
    ensure_cursor_bol(prebuf, &prelen, (int)sizeof(prebuf));

    char full_buf[LINE_MAX_LEN] = {0};
    int full_len = 0;
    char buf[LINE_MAX_LEN] = {0};
    int len = 0;
    int pos = 0;
    int h_idx = h ? h->count : 0;
    const char *base_prompt = prompt ? prompt : "mysh> ";
    const char *cur_prompt = base_prompt;

    redraw(cur_prompt, buf, len, pos);

    char c;
    while(1){
        ssize_t n;
        if(prepos < prelen){
            c = prebuf[prepos++];
            n = 1;
        } else {
            n = read(STDIN_FILENO, &c, 1);
        }
        if(n == -1){
            if(errno == EINTR){
                if(got_sigterm){
                    tcsetattr(STDIN_FILENO, TCSANOW, &old);
                    sigaction(SIGINT, &sa_old_int, NULL);
                    sigaction(SIGTERM, &sa_old_term, NULL);
                    sigaction(SIGHUP, &sa_old_hup, NULL);
                    return -1;
                }
                if(got_sigint){
                    got_sigint = 0;
                    puts("^C");
                    full_buf[0] = '\0';
                    full_len = 0;
                    buf[0] = '\0';
                    len = 0;
                    pos = 0;
                    h_idx = h ? h->count : 0;
                    cur_prompt = base_prompt;
                    redraw(cur_prompt, buf, len, pos);
                }
                continue;
            }
            tcsetattr(STDIN_FILENO, TCSANOW, &old);
            sigaction(SIGINT, &sa_old_int, NULL);
            sigaction(SIGTERM, &sa_old_term, NULL);
            sigaction(SIGHUP, &sa_old_hup, NULL);
            return -1;
        }
        if(n == 0){
            if(len == 0 && full_len == 0){
                puts("");
                tcsetattr(STDIN_FILENO, TCSANOW, &old);
                sigaction(SIGINT, &sa_old_int, NULL);
                sigaction(SIGTERM, &sa_old_term, NULL);
                sigaction(SIGHUP, &sa_old_hup, NULL);
                return -1;
            }
            if(full_len + len < limit - 1){
                memcpy(full_buf + full_len, buf, (size_t)(len + 1));
                full_len += len;
            }
            putchar('\n');
            break;
        }
        if(c == KEY_EOT){
            if(len == 0 && full_len == 0){
                puts("");
                tcsetattr(STDIN_FILENO, TCSANOW, &old);
                sigaction(SIGINT, &sa_old_int, NULL);
                sigaction(SIGTERM, &sa_old_term, NULL);
                sigaction(SIGHUP, &sa_old_hup, NULL);
                return -1;
            }
            if(len == 0 && full_len > 0){
                putchar('\n');
                break;
            }
            continue;
        }
        if(c == '\n' || c == '\r'){
            putchar('\n');
            if(full_len + len >= limit - 1){
                fprintf(stderr, "mysh: lexer: превышена максимальная длина строки\n");
                tcsetattr(STDIN_FILENO, TCSANOW, &old);
                sigaction(SIGINT, &sa_old_int, NULL);
                sigaction(SIGTERM, &sa_old_term, NULL);
                sigaction(SIGHUP, &sa_old_hup, NULL);
                return -2;
            }
            memcpy(full_buf + full_len, buf, (size_t)(len + 1));
            full_len += len;

            int cont = check_line_incomplete(full_buf, &full_len);
            if(cont == 1){
                buf[0] = '\0';
                len = 0;
                pos = 0;
                cur_prompt = "> ";
                redraw(cur_prompt, buf, len, pos);
                continue;
            }
            if(cont == 2){
                if(full_len >= limit - 1){
                    fprintf(stderr, "mysh: lexer: превышена максимальная длина строки\n");
                    tcsetattr(STDIN_FILENO, TCSANOW, &old);
                    sigaction(SIGINT, &sa_old_int, NULL);
                    sigaction(SIGTERM, &sa_old_term, NULL);
                    sigaction(SIGHUP, &sa_old_hup, NULL);
                    return -2;
                }
                full_buf[full_len++] = '\n';
                full_buf[full_len] = '\0';
                buf[0] = '\0';
                len = 0;
                pos = 0;
                cur_prompt = "> ";
                redraw(cur_prompt, buf, len, pos);
                continue;
            }
            break;
        }
        if(c == KEY_DEL || c == KEY_BS){
            if(pos > 0){
                int prev = pos - 1;
                while(prev > 0 && is_utf8_cont((unsigned char)buf[prev])) prev--;
                int d = pos - prev;
                memmove(buf + prev, buf + pos, (size_t)(len - pos + 1));
                pos = prev;
                len -= d;
                redraw(cur_prompt, buf, len, pos);
            }
            continue;
        }
        if(c == KEY_TAB){
            handle_tab(buf, &len, &pos, limit - full_len);
            redraw(cur_prompt, buf, len, pos);
            continue;
        }
        if(c == KEY_ESC){
            handle_escape_seq(h, cur_prompt, buf, &len, &pos, &h_idx, limit - full_len);
            continue;
        }
        if((unsigned char)c >= KEY_PRINT_MIN && full_len + len < limit - 1){
            memmove(buf + pos + 1, buf + pos, (size_t)(len - pos + 1));
            buf[pos] = c;
            pos++;
            len++;
            redraw(cur_prompt, buf, len, pos);
        }
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    sigaction(SIGINT, &sa_old_int, NULL);
    sigaction(SIGTERM, &sa_old_term, NULL);
    sigaction(SIGHUP, &sa_old_hup, NULL);
    snprintf(out, (size_t)max_len, "%s", full_buf);
    history_add(h, out);
    return full_len;
}