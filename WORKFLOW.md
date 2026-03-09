# mini-bash Workflow Guide

This document explains the logic behind the current `mini-bash` implementation and the workflow for building a shell like this from scratch.

It is not just a feature list. The goal is to show the actual execution model:

1. Read input from the user.
2. Convert raw text into tokens.
3. Convert tokens into structured commands.
4. Decide whether a command is a builtin or an external process.
5. Wire file descriptors for redirection and pipelines.
6. Start child processes.
7. Wait, or keep them in the background.

The current implementation lives in `main.c` and is designed to run natively on Windows with MinGW, while still keeping a POSIX fallback path in the source.

## 1. Mental Model

A shell is not a program that "does the work" itself.

A shell is a coordinator:

- It reads a command line.
- It interprets the syntax.
- It updates its own state for builtins like `cd`.
- It launches other programs for external commands.
- It rewires input/output so those programs can read from files, write to files, or stream into each other.

That is the core idea behind any shell.

Example:

```sh
cmd /c dir | findstr main.c > out.txt
```

The shell does not implement `dir` or `findstr`.

It does this instead:

1. Parse the line into two command segments.
2. Create a pipe.
3. Start the first process with its stdout connected to the pipe.
4. Start the second process with its stdin connected to the pipe.
5. Redirect the second process's stdout to `out.txt`.
6. Wait for both to finish.

## 2. Core Data Structures

The implementation stays manageable because it separates raw text from structured commands.

### `StrVec`

`StrVec` is a dynamic array of strings.

It is used after tokenization, when the shell has not yet decided what each token means.

Example tokens for:

```sh
cmd /c dir | findstr main.c > out.txt
```

look like:

```text
["cmd", "/c", "dir", "|", "findstr", "main.c", ">", "out.txt"]
```

### `Command`

`Command` stores one command segment:

- `argv`: the argument vector
- `input_redir`: optional input file for `<`
- `output_redir`: optional output file for `>` or `>>`
- `append_output`: whether output is append mode

This is the unit that gets executed as a single process.

Example:

```sh
findstr main.c > out.txt
```

becomes roughly:

```text
argv = ["findstr", "main.c"]
input_redir = null
output_redir = "out.txt"
append_output = 0
```

### `Pipeline`

`Pipeline` stores a sequence of `Command` objects plus the background flag:

- `cmds`: ordered command list
- `background`: whether the line ended with `&`

Example:

```sh
cmd /c dir | findstr main.c > out.txt &
```

becomes:

- command 1: `cmd /c dir`
- command 2: `findstr main.c > out.txt`
- background: `true`

### `ShellControl`

This stores shell-level control decisions:

- `should_exit`
- `exit_code`

This matters because a builtin like `exit` must signal the shell loop to stop.

## 3. Platform Layer

The file starts by normalizing OS-specific APIs through macros.

On Windows:

- `OPEN` maps to `_open`
- `DUP` maps to `_dup`
- `DUP2` maps to `_dup2`
- `CLOSE` maps to `_close`
- `CHDIR` maps to `_chdir`
- `GETCWD` maps to `_getcwd`
- `PIPE` maps to `_pipe`

This keeps the rest of the code readable. Higher-level logic can say "open a file" or "duplicate stdout" without repeating platform-specific calls everywhere.

This is a useful design rule for systems code:

- isolate platform differences near the top
- keep the control flow below that as uniform as possible

## 4. REPL: The Main Shell Loop

The shell loop in `main()` does the same high-level work every iteration:

1. Reap finished background jobs.
2. Print the prompt.
3. Read one line.
4. Skip empty input.
5. Tokenize the line.
6. Parse the tokens into a `Pipeline`.
7. Execute the pipeline.
8. Free temporary memory.
9. Exit the loop if a builtin asked for it.

This structure matters because it separates concerns cleanly:

- input handling
- syntax processing
- execution
- cleanup

If a parse error happens, the shell reports it and returns to the prompt. It does not crash or carry broken state into the next command.

## 5. Reading Input

The shell uses `read_line()` instead of `getline()`.

Why?

- `getline()` is not consistently available in this Windows toolchain.
- A manual line reader keeps the implementation portable across the toolchains used here.

`read_line()`:

1. Reads characters one by one from `stdin`.
2. Grows a buffer dynamically.
3. Stops on newline or EOF.
4. Returns `NULL` only when there is no input to return.

This is enough for a simple REPL.

## 6. Tokenization

Tokenization answers this question:

"What are the raw pieces of this command line?"

The tokenizer does not yet know whether a token is a program name, filename, or redirection target. It only breaks the line into meaningful pieces.

The current tokenizer recognizes:

- plain words
- operators: `|`, `<`, `>`, `>>`, `&`
- single-quoted strings
- double-quoted strings
- backslash escapes

### Example

Input:

```sh
cmd /c "echo hello world" > out.txt
```

Tokens:

```text
["cmd", "/c", "echo hello world", ">", "out.txt"]
```

### Why tokenization is separate from parsing

Because these are different jobs:

- tokenization finds the pieces
- parsing decides what each piece means

That separation keeps the code simpler and easier to extend.

## 7. Parsing Into Commands

`parse_pipeline()` walks through the token list and builds a `Pipeline`.

It applies a few direct rules:

- `|` ends the current command and starts the next one
- `<` attaches an input file to the current command
- `>` and `>>` attach an output file to the current command
- `&` is only valid at the end and marks the whole pipeline as background
- everything else is an argument in `argv`

### Example

Input tokens:

```text
["cmd", "/c", "dir", "|", "findstr", "main.c", ">", "out.txt"]
```

Parsed result:

Command 1:

```text
argv = ["cmd", "/c", "dir"]
```

Command 2:

```text
argv = ["findstr", "main.c"]
output_redir = "out.txt"
```

### Important parser validations

The parser rejects malformed input such as:

- `| ls`
- `ls |`
- `>`
- `cmd & more`
- `<` without a filename

That is important because execution code should not have to guess what broken syntax means.

## 8. Builtins vs External Commands

The shell supports these builtins:

- `cd`
- `pwd`
- `exit`

These are special because they affect shell state.

### Why `cd` must be builtin

If the shell started a child process just to run `cd`, the child could change its own directory, but the parent shell would stay where it was.

That means this would not work:

```sh
cd some-folder
pwd
```

So `cd` must run in the shell process itself.

### Why `exit` must be builtin

For the same reason: `exit` must terminate the shell loop, not just a child process.

### Why `pwd` is also a builtin here

`pwd` could be external, but keeping it builtin makes the example smaller and keeps the "shell manages its own process state" story consistent.

## 9. Running Builtins in the Parent

For a single foreground builtin, the shell uses `run_builtin_in_parent()`.

That function:

1. Saves the shell's current stdin/stdout.
2. Applies any requested redirections.
3. Runs the builtin directly.
4. Flushes output.
5. Restores the original stdin/stdout.

This is subtle but important.

Consider:

```sh
pwd > here.txt
```

The builtin must still run in the parent process, but its output must go to a file instead of the terminal.

The save-redirect-run-restore pattern solves that cleanly.

## 10. The Windows Process Model Used Here

The current implementation does not use `fork()` on Windows.

Instead it uses the MinGW/CRT process API:

- `_spawnvp(_P_NOWAIT, ...)` to start a child process
- `_pipe()` to create pipes
- `_dup()` / `_dup2()` to temporarily rewire stdin/stdout before spawn

### Why this works

On Windows, `_spawnvp()` starts a new process using the current file descriptor setup. So the shell can:

1. duplicate its own stdin/stdout
2. replace them temporarily with the desired pipe/file handles
3. call `_spawnvp()`
4. restore its original stdin/stdout

That gives each child process the right input/output wiring without permanently changing the shell's own console streams.

This is the same high-level idea as `dup2()` before `exec` on Unix, but implemented using the Windows CRT.

## 11. Why Builtins Need a Helper Process in Pipelines

There is one tricky Windows-specific issue.

A builtin like `pwd` normally runs inside the shell process.

But inside a pipeline, each stage must behave like an independent process.

Example:

```sh
pwd | findstr Projects
```

If the shell ran `pwd` directly in the parent while also building the rest of the pipeline, the parent shell would be occupying a pipeline stage instead of coordinating the pipeline.

So the implementation uses a helper mode:

```text
myshell.exe --builtin-run pwd
```

`build_spawn_argv()` detects when a command is builtin and rewrites the command line so the shell launches another copy of itself in helper mode.

Then `main()` checks for `--builtin-run` and directly executes the builtin logic in that helper process.

This is an elegant trick because it gives builtins process-like behavior when needed, without duplicating execution code in a separate helper binary.

## 12. Redirection Logic

Redirection is not magic. It is just file descriptor reassignment.

For input redirection:

```sh
findstr hello < input.txt
```

the shell:

1. opens `input.txt`
2. arranges for that file descriptor to become the child's stdin

For output redirection:

```sh
cmd /c echo hello > out.txt
```

the shell:

1. opens `out.txt` with truncate mode
2. arranges for that descriptor to become the child's stdout

For append redirection:

```sh
cmd /c echo hello >> out.txt
```

the file is opened in append mode instead.

### Rule that matters

Redirection belongs to the current command segment, not to the whole line.

Example:

```sh
cmd /c dir | findstr main.c > out.txt
```

This means:

- `cmd /c dir` writes into the pipe
- `findstr main.c` reads from the pipe
- the final output of `findstr` goes to `out.txt`

That is why the parser stores redirection on each `Command`, not on `Pipeline`.

## 13. Pipeline Execution

`execute_pipeline()` is the heart of the shell.

For each command stage, it decides:

- what stdin should be
- what stdout should be
- whether a pipe is needed to the next stage

### The algorithm

For command `i`:

1. If this is not the last command, create a pipe.
2. Decide the command's input:
   - if `< file` is present, use that file
   - else if there is a previous pipe read end, use that
   - else inherit normal stdin
3. Decide the command's output:
   - if `> file` or `>> file` is present, use that file
   - else if another stage follows, use the new pipe's write end
   - else inherit normal stdout
4. Spawn the process with those fds wired in.
5. Close descriptors the parent no longer needs.
6. Carry the new pipe read end into the next iteration.

### Why descriptor closing matters

Pipes break if unused ends stay open in the wrong process.

If the parent forgets to close a pipe write end, the reader may never see EOF and can hang waiting for more data.

So cleanup is part of the execution algorithm, not an afterthought.

## 14. Waiting and Exit Status

For foreground jobs, the shell waits for every started process.

The current shell reports the exit code of the last process in the pipeline as the pipeline status. That matches common shell behavior.

For background jobs:

- the shell does not block
- it stores the process handles in a global job list
- the next REPL iteration calls `reap_background_jobs()`

That keeps the prompt responsive while still cleaning up finished background processes.

## 15. Example End-to-End Walkthrough

Take this line:

```sh
cmd /c dir | findstr main.c > out.txt
```

### Step 1: Read

The shell reads the line from the terminal into a buffer.

### Step 2: Tokenize

It becomes:

```text
["cmd", "/c", "dir", "|", "findstr", "main.c", ">", "out.txt"]
```

### Step 3: Parse

It becomes a pipeline with two commands:

Command 1:

```text
argv = ["cmd", "/c", "dir"]
```

Command 2:

```text
argv = ["findstr", "main.c"]
output_redir = "out.txt"
```

### Step 4: Execute stage 1

The shell creates a pipe.

Stage 1 receives:

- stdin: inherited console stdin
- stdout: pipe write end

The shell spawns:

```text
cmd /c dir
```

### Step 5: Execute stage 2

Stage 2 receives:

- stdin: pipe read end from stage 1
- stdout: file `out.txt`

The shell spawns:

```text
findstr main.c
```

### Step 6: Parent cleanup

The shell closes its copies of unused pipe/file descriptors.

### Step 7: Wait

The shell waits for both processes and returns to the prompt when they finish.

That is the full shell workflow in one line.

## 16. Memory Management Strategy

Because this is C, every stage allocates temporary state:

- token strings
- argument vectors
- parsed command arrays

The shell frees them after each command loop iteration.

The cleanup strategy is simple:

- token memory belongs to `StrVec`
- parsed command memory belongs to `Pipeline`
- line input belongs to the local `line` buffer

The important rule is:

- whoever allocates a structure should clearly own its cleanup path

Without that rule, parser and executor bugs become much harder to debug.

## 17. Error Handling Strategy

The shell mostly follows this pattern:

1. try an operation
2. print a targeted error message on failure
3. clean up partial state
4. return to the prompt

Examples:

- parse errors reject malformed syntax early
- file open failures stop the current command
- spawn failures wait for already-started children before returning

This is exactly the kind of defensive control flow a shell needs, because shells spend most of their life handling partial failure.

## 18. How to Build This Tool From Scratch

If you were building this from zero, the right workflow is incremental.

### Stage 1: REPL

Implement:

- prompt
- line reading
- command echo/debug print

Goal:

- prove the shell loop works

### Stage 2: Simple command execution

Implement:

- split on whitespace
- start one external process
- wait for it

Goal:

- prove the shell can delegate to the OS

### Stage 3: Builtins

Implement:

- `cd`
- `exit`
- `pwd`

Goal:

- learn which commands must mutate shell state

### Stage 4: Proper tokenizer

Implement:

- quotes
- escapes
- operator tokens

Goal:

- stop relying on naive whitespace splitting

### Stage 5: Parser

Implement:

- `Command`
- `Pipeline`
- redirection fields
- syntax validation

Goal:

- make execution run off structured data instead of ad hoc text inspection

### Stage 6: Redirection

Implement:

- open input/output files
- replace stdin/stdout for the child

Goal:

- understand descriptor wiring

### Stage 7: Pipelines

Implement:

- pipe creation
- per-stage stdin/stdout assignment
- parent cleanup of unused ends

Goal:

- understand stream composition

### Stage 8: Background jobs

Implement:

- non-blocking launch
- handle storage
- periodic cleanup

Goal:

- understand process lifecycle beyond foreground commands

That sequence keeps complexity under control.

## 19. Design Tradeoffs in This Implementation

This shell is intentionally small, so it avoids some hard problems:

- no variable expansion like `%PATH%` or `$HOME`
- no command substitution
- no parentheses/subshell grammar
- no job control beyond basic background tracking
- no advanced quoting rules of `cmd.exe`, PowerShell, or POSIX shells

That is the right tradeoff for a learning shell.

Trying to implement full shell compatibility too early usually collapses the design.

## 20. What This Project Teaches

Building a shell like this teaches a few important systems ideas:

- the shell is a process orchestrator
- syntax and execution should be separate layers
- builtins exist because some commands must change shell state
- pipes are just connected byte streams
- redirection is just descriptor reassignment
- process cleanup is part of correctness
- portability becomes a real design problem when you leave the POSIX world

That last point matters here especially:

The original shell model is naturally Unix-shaped, but this version shows how to preserve the same shell concepts on Windows with a different process API.

## 21. Good Next Steps

If you want to deepen this project further, the next valuable additions are:

1. environment variable expansion
2. command history and line editing
3. better quoting rules
4. stderr redirection
5. richer job control
6. tests for parser and executor edge cases

Those extend the shell without changing its core architecture.
