# mini-bash

A compact shell implementation in C that covers:

- REPL prompt (`myshell>`)
- Builtins: `cd`, `pwd`, `exit`
- External commands on Windows via `_spawnvp`
- Redirection: `<`, `>`, `>>`
- Pipelines: single and multi-stage (`a | b | c`)
- Pipes + redirection (`cmd /c dir | findstr txt > out.txt`)
- Background jobs with `&` (basic support)
- Basic quoting (`"..."`, `'...'`) and backslash escapes

Implementation notes: see `WORKFLOW.md` for a detailed explanation of the parser, executor, redirection, pipelines, and the overall build-up of a shell like this.

## Build

```sh
gcc -std=c11 -Wall -Wextra -Wpedantic -O2 main.c -o myshell.exe
```

## Run

```sh
.\myshell.exe
```

## Quick checks

```sh
# external command
cmd /c echo hello

# builtin
pwd

# redirection
cmd /c echo one > out.txt
cmd /c type out.txt
cmd /c echo two >> out.txt

# pipeline
cmd /c echo hello | findstr h

# pipeline + redirection
cmd /c dir | findstr main.c > filtered.txt
cmd /c type filtered.txt
```

## Notes

- The current implementation runs natively on Windows with MinGW `gcc`.
- Builtins run in-process for single foreground commands, so `cd` changes the shell's working directory.
- For builtins inside pipelines/background jobs, the shell starts a helper instance of itself so pipeline behavior still works.
