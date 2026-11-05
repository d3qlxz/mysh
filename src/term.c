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

#define HIST_MAX 100
#define LINE_MAX_LEN 4096

static char hist[HIST_MAX][LINE_MAX_LEN];
static int hist_count = 0;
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

void history_add(const char *line){
    if(!line || line[0] == '\0') return;
    if(strchr(line, '\n') != NULL) return;
    if(hist_count > 0 && strcmp(hist[hist_count - 1], line) == 0) return;
    if(hist_count < HIST_MAX){
        snprintf(hist[hist_count], LINE_MAX_LEN, "%s", line);
        hist_count++;
    } else {
        for(int i = 1; i < HIST_MAX; i++) strcpy(hist[i - 1], hist[i]);
        snprintf(hist[HIST_MAX - 1], LINE_MAX_LEN, "%s", line);
    }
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
            } else if(c == ' ' || c == '\t'){
                at_word_start = 1;
            } else if(c == '\r'){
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
                if(buf[i + 1] == '"' || buf[i + 1] == '\\'){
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

static void handle_tab(char *buf, int *len, int *pos, int limit){
    int start = *pos;
    while(start > 0 && !is_tab_stop(buf[start - 1])){
        start--;
    }
    int plen = *pos - start;
    if(plen < 0 || plen >= 255) return;

    char pref[256];
    memcpy(pref, buf + start, (size_t)plen);
    pref[plen] = '\0';

    char dir_path[256] = ".";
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
    struct dirent *e;
    while((e = readdir(d)) != NULL){
        if(strcmp(e->d_name, ".") == 0) continue;
        if(strcmp(e->d_name, "..") == 0) continue;
        if(e->d_name[0] == '.' && file_pref[0] != '.') continue;
        if(strncmp(e->d_name, file_pref, fplen) == 0){
            const char *add = e->d_name + fplen;
            int alen = (int)strlen(add);
            if(*len + alen + 2 < limit){
                memmove(buf + *pos + alen, buf + *pos, (size_t)(*len - *pos + 1));
                memcpy(buf + *pos, add, (size_t)alen);
                *len += alen;
                *pos += alen;

                char full_path[1024];
                if(strcmp(dir_path, "/") == 0){
                    snprintf(full_path, sizeof(full_path), "/%s", e->d_name);
                } else {
                    snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, e->d_name);
                }
                struct stat st;
                if(stat(full_path, &st) == 0 && S_ISDIR(st.st_mode)){
                    memmove(buf + *pos + 1, buf + *pos, (size_t)(*len - *pos + 1));
                    buf[*pos] = '/';
                    (*len)++;
                    (*pos)++;
                }
            }
            break;
        }
    }
    closedir(d);
}

static int read_byte_timeout(char *out, int timeout_ms){
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    int r = poll(&pfd, 1, timeout_ms);
    if(r <= 0) return 0;
    ssize_t n = read(STDIN_FILENO, out, 1);
    return (n == 1) ? 1 : 0;
}

static void handle_escape_seq(const char *prompt, char *buf, int *len, int *pos, int *h_idx, int avail){
    char s0 = 0;
    if(!read_byte_timeout(&s0, 25)) return;

    if(s0 == 'O'){
        char s1 = 0;
        if(!read_byte_timeout(&s1, 25)) return;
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
        if(!read_byte_timeout(&ch, 25)) break;
        seq[slen++] = ch;
        if((unsigned char)ch >= 0x40 && (unsigned char)ch <= 0x7E) break;
    }
    if(slen == 0) return;

    char final = seq[slen - 1];
    if(slen == 1){
        if(final == 'A'){
            if(*h_idx > 0 && avail > 1){
                (*h_idx)--;
                snprintf(buf, (size_t)avail, "%s", hist[*h_idx]);
                *len = (int)strlen(buf);
                *pos = *len;
                redraw(prompt, buf, *len, *pos);
            }
        } else if(final == 'B'){
            if(*h_idx < hist_count - 1 && avail > 1){
                (*h_idx)++;
                snprintf(buf, (size_t)avail, "%s", hist[*h_idx]);
                *len = (int)strlen(buf);
                *pos = *len;
                redraw(prompt, buf, *len, *pos);
            } else if(*h_idx == hist_count - 1){
                *h_idx = hist_count;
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

int read_command_line(char *out, int max_len, int interactive, const char *prompt){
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
                if(cont == 1){
                    continue;
                }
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
    sa_int.sa_flags = 0;
    sigaction(SIGINT, &sa_int, &sa_old_int);

    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = sigterm_handler;
    sigemptyset(&sa_term.sa_mask);
    sa_term.sa_flags = 0;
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

    char full_buf[LINE_MAX_LEN] = {0};
    int full_len = 0;
    char buf[LINE_MAX_LEN] = {0};
    int len = 0;
    int pos = 0;
    int h_idx = hist_count;
    const char *base_prompt = prompt ? prompt : "mysh> ";
    const char *cur_prompt = base_prompt;

    redraw(cur_prompt, buf, len, pos);

    char c;
    while(1){
        ssize_t n = read(STDIN_FILENO, &c, 1);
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
                    h_idx = hist_count;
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
        if(c == 4){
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
        if(c == 127 || c == '\b'){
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
        if(c == '\t'){
            handle_tab(buf, &len, &pos, limit - full_len);
            redraw(cur_prompt, buf, len, pos);
            continue;
        }
        if(c == '\033'){
            handle_escape_seq(cur_prompt, buf, &len, &pos, &h_idx, limit - full_len);
            continue;
        }
        if((unsigned char)c >= 32 && full_len + len < limit - 1){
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
    history_add(out);
    return full_len;
}