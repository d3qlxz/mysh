# mysh

Интерпретатор командной строки POSIX

## Структура проекта

```text
.
├── Makefile
└── src/
    ├── shell.h
    ├── main.c
    ├── term.h / term.c
    ├── lexer.h / lexer.c
    ├── parser.h / parser.c
    ├── jobs.h / jobs.c
    ├── builtins.h / builtins.c
    └── exec.h / exec.c
```

## Сборка

```bash
make        # обычная сборка (gcc -std=c11 -Wall -Wextra)
make debug  # сборка с AddressSanitizer и UndefinedBehaviorSanitizer
make clean  # удаление бинарника и объектных файлов
```

## Запуск

```bash
./mysh                                  # интерактивный режим
./mysh -c 'echo hello | tr a-z A-Z'     # выполнение одной команды
./mysh --dump-tokens -c 'echo hi && ls' # печать потока токенов
./mysh --dump-ast -c '(cd /tmp && pwd)' # печать синтаксического дерева
./mysh < script.sh                      # неинтерактивный режим из stdin
```

## Коды возврата

- `0` — успешное выполнение
- `1` — ошибка перенаправления или встроенной команды
- `2` — лексическая, синтаксическая ошибка или неверные аргументы запуска
- `126` — файл найден, но не может быть выполнен (нет прав или это каталог)
- `127` — команда не найдена
- `128 + N` — завершение команды по сигналу `N`