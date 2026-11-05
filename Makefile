CC = gcc
CSTD := $(shell $(CC) -std=c23 -x c -E /dev/null >/dev/null 2>&1 && echo -std=c23 || echo -std=c2x)
CFLAGS = $(CSTD) -Wall -Wextra -D_POSIX_C_SOURCE=200809L
DEBUG_FLAGS = -g -fsanitize=address,undefined

SRC = src/main.c src/term.c src/lexer.c src/parser.c src/redir.c src/jobs.c src/builtins.c src/exec.c
HDR = src/shell.h src/term.h src/lexer.h src/parser.h src/redir.h src/jobs.h src/builtins.h src/exec.h
TARGET = mysh

all: $(TARGET)

$(TARGET): $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(SRC) -o $(TARGET)

debug: $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(DEBUG_FLAGS) $(SRC) -o $(TARGET)

clean:
	rm -f $(TARGET) *.o

.PHONY: all debug clean
