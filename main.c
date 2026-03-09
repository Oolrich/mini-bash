#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#define OPEN _open
#define DUP _dup
#define DUP2 _dup2
#define CLOSE _close
#define CHDIR _chdir
#define GETCWD _getcwd
#define PIPE(fds) _pipe((fds), 4096, _O_BINARY)
#define OPEN_READ_FLAGS (_O_RDONLY | _O_BINARY)
#define OPEN_WRITE_FLAGS (_O_WRONLY | _O_CREAT | _O_BINARY)
#define OPEN_MODE (_S_IREAD | _S_IWRITE)
#define STDIN_FD 0
#define STDOUT_FD 1
#else
#define OPEN open
#define DUP dup
#define DUP2 dup2
#define CLOSE close
#define CHDIR chdir
#define GETCWD getcwd
#define PIPE(fds) pipe(fds)
#define OPEN_READ_FLAGS O_RDONLY
#define OPEN_WRITE_FLAGS (O_WRONLY | O_CREAT)
#define OPEN_MODE 0644
#define STDIN_FD STDIN_FILENO
#define STDOUT_FD STDOUT_FILENO
#endif

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} StrVec;

typedef struct {
    char **argv;
    size_t argc;
    size_t cap;
    char *input_redir;
    char *output_redir;
    int append_output;
} Command;

typedef struct {
    Command *cmds;
    size_t count;
    size_t cap;
    int background;
} Pipeline;

typedef struct {
    int should_exit;
    int exit_code;
} ShellControl;

#ifdef _WIN32
typedef struct {
    HANDLE *items;
    size_t count;
    size_t cap;
} JobVec;

static JobVec g_jobs = {0};
static char g_program_path[MAX_PATH] = {0};
#endif

static char *xstrdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *copy = malloc(len);
    if (!copy) {
        perror("malloc");
        exit(1);
    }
    memcpy(copy, s, len);
    return copy;
}

static int grow_buffer(void **buf, size_t *cap, size_t elem_size) {
    void *next;
    size_t new_cap = (*cap == 0) ? 8 : *cap * 2;
    next = realloc(*buf, new_cap * elem_size);
    if (!next) {
        perror("realloc");
        return -1;
    }
    *buf = next;
    *cap = new_cap;
    return 0;
}

static void strvec_free(StrVec *v) {
    size_t i;
    if (!v) {
        return;
    }
    for (i = 0; i < v->count; i++) {
        free(v->items[i]);
    }
    free(v->items);
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

static int strvec_push_owned(StrVec *v, char *s) {
    if (v->count == v->cap) {
        if (grow_buffer((void **)&v->items, &v->cap, sizeof(*v->items)) != 0) {
            free(s);
            return -1;
        }
    }
    v->items[v->count++] = s;
    return 0;
}

static int is_operator_char(char c) {
    return c == '|' || c == '<' || c == '>' || c == '&';
}

static int sb_push_char(char **buf, size_t *len, size_t *cap, char c) {
    if (*len + 1 >= *cap) {
        char *next;
        size_t new_cap = (*cap == 0) ? 16 : *cap * 2;
        next = realloc(*buf, new_cap);
        if (!next) {
            perror("realloc");
            return -1;
        }
        *buf = next;
        *cap = new_cap;
    }
    (*buf)[(*len)++] = c;
    return 0;
}

static int tokenize_line(const char *line, StrVec *out_tokens) {
    size_t i = 0;

    while (line[i] != '\0') {
        char c = line[i];

        if (isspace((unsigned char)c)) {
            i++;
            continue;
        }

        if (is_operator_char(c)) {
            if (c == '>' && line[i + 1] == '>') {
                if (strvec_push_owned(out_tokens, xstrdup(">>")) != 0) {
                    return -1;
                }
                i += 2;
            } else {
                char op[2];
                op[0] = c;
                op[1] = '\0';
                if (strvec_push_owned(out_tokens, xstrdup(op)) != 0) {
                    return -1;
                }
                i++;
            }
            continue;
        }

        {
            char *buf = NULL;
            size_t len = 0;
            size_t cap = 0;

            while (line[i] != '\0' &&
                   !isspace((unsigned char)line[i]) &&
                   !is_operator_char(line[i])) {
                if (line[i] == '\'' || line[i] == '"') {
                    char quote = line[i++];

                    while (line[i] != '\0' && line[i] != quote) {
                        if (line[i] == '\\' && quote == '"' && line[i + 1] != '\0') {
                            i++;
                        }
                        if (sb_push_char(&buf, &len, &cap, line[i]) != 0) {
                            free(buf);
                            return -1;
                        }
                        i++;
                    }

                    if (line[i] != quote) {
                        fprintf(stderr, "parse error: unmatched quote\n");
                        free(buf);
                        return -1;
                    }
                    i++;
                } else if (line[i] == '\\' && line[i + 1] != '\0') {
                    i++;
                    if (sb_push_char(&buf, &len, &cap, line[i]) != 0) {
                        free(buf);
                        return -1;
                    }
                    i++;
                } else {
                    if (sb_push_char(&buf, &len, &cap, line[i]) != 0) {
                        free(buf);
                        return -1;
                    }
                    i++;
                }
            }

            if (sb_push_char(&buf, &len, &cap, '\0') != 0) {
                free(buf);
                return -1;
            }
            if (strvec_push_owned(out_tokens, buf) != 0) {
                return -1;
            }
        }
    }

    return 0;
}

static void command_init(Command *cmd) {
    memset(cmd, 0, sizeof(*cmd));
}

static void command_free(Command *cmd) {
    size_t i;
    if (!cmd) {
        return;
    }
    for (i = 0; i < cmd->argc; i++) {
        free(cmd->argv[i]);
    }
    free(cmd->argv);
    free(cmd->input_redir);
    free(cmd->output_redir);
    command_init(cmd);
}

static int command_push_arg(Command *cmd, const char *arg) {
    if (cmd->argc + 1 >= cmd->cap) {
        if (grow_buffer((void **)&cmd->argv, &cmd->cap, sizeof(*cmd->argv)) != 0) {
            return -1;
        }
    }
    cmd->argv[cmd->argc++] = xstrdup(arg);
    cmd->argv[cmd->argc] = NULL;
    return 0;
}

static int pipeline_push_command(Pipeline *pl, Command *cmd) {
    if (pl->count == pl->cap) {
        if (grow_buffer((void **)&pl->cmds, &pl->cap, sizeof(*pl->cmds)) != 0) {
            return -1;
        }
    }
    pl->cmds[pl->count++] = *cmd;
    command_init(cmd);
    return 0;
}

static void pipeline_free(Pipeline *pl) {
    size_t i;
    if (!pl) {
        return;
    }
    for (i = 0; i < pl->count; i++) {
        command_free(&pl->cmds[i]);
    }
    free(pl->cmds);
    pl->cmds = NULL;
    pl->count = 0;
    pl->cap = 0;
    pl->background = 0;
}

static int parse_pipeline(const StrVec *tokens, Pipeline *out_pl) {
    size_t i;
    Command current;
    command_init(&current);

    for (i = 0; i < tokens->count; i++) {
        const char *t = tokens->items[i];

        if (strcmp(t, "|") == 0) {
            if (current.argc == 0) {
                fprintf(stderr, "parse error: empty command around pipe\n");
                command_free(&current);
                return -1;
            }
            if (pipeline_push_command(out_pl, &current) != 0) {
                command_free(&current);
                return -1;
            }
            continue;
        }

        if (strcmp(t, "&") == 0) {
            if (i != tokens->count - 1) {
                fprintf(stderr, "parse error: '&' must be at end\n");
                command_free(&current);
                return -1;
            }
            out_pl->background = 1;
            continue;
        }

        if (strcmp(t, "<") == 0) {
            if (i + 1 >= tokens->count) {
                fprintf(stderr, "parse error: missing file after '<'\n");
                command_free(&current);
                return -1;
            }
            free(current.input_redir);
            current.input_redir = xstrdup(tokens->items[++i]);
            continue;
        }

        if (strcmp(t, ">") == 0 || strcmp(t, ">>") == 0) {
            if (i + 1 >= tokens->count) {
                fprintf(stderr, "parse error: missing file after '%s'\n", t);
                command_free(&current);
                return -1;
            }
            free(current.output_redir);
            current.output_redir = xstrdup(tokens->items[++i]);
            current.append_output = (strcmp(t, ">>") == 0);
            continue;
        }

        if (command_push_arg(&current, t) != 0) {
            command_free(&current);
            return -1;
        }
    }

    if (current.argc == 0) {
        if (out_pl->count > 0) {
            fprintf(stderr, "parse error: trailing pipe\n");
            command_free(&current);
            return -1;
        }
        command_free(&current);
        return 0;
    }

    if (pipeline_push_command(out_pl, &current) != 0) {
        command_free(&current);
        return -1;
    }

    return 0;
}

static int is_builtin(const Command *cmd) {
    if (cmd->argc == 0) {
        return 0;
    }
    return strcmp(cmd->argv[0], "cd") == 0 ||
           strcmp(cmd->argv[0], "exit") == 0 ||
           strcmp(cmd->argv[0], "pwd") == 0;
}

static int parse_exit_code(const Command *cmd, int *out_code) {
    char *end = NULL;
    long v = 0;
    if (cmd->argc <= 1) {
        *out_code = 0;
        return 0;
    }
    errno = 0;
    v = strtol(cmd->argv[1], &end, 10);
    if (errno != 0 || *cmd->argv[1] == '\0' || (end && *end != '\0')) {
        fprintf(stderr, "exit: numeric argument required\n");
        *out_code = 2;
        return -1;
    }
    *out_code = (int)(v & 0xff);
    return 0;
}

static const char *default_cd_target(void) {
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || *home == '\0') {
        home = getenv("USERPROFILE");
    }
#endif
    if (!home || *home == '\0') {
        home = ".";
    }
    return home;
}

static int run_builtin(Command *cmd, int in_parent, ShellControl *ctl) {
    if (strcmp(cmd->argv[0], "cd") == 0) {
        const char *dir = NULL;
        if (cmd->argc > 2) {
            fprintf(stderr, "cd: too many arguments\n");
            return 1;
        }
        dir = (cmd->argc == 2) ? cmd->argv[1] : default_cd_target();
        if (CHDIR(dir) != 0) {
            perror("cd");
            return 1;
        }
        return 0;
    }

    if (strcmp(cmd->argv[0], "pwd") == 0) {
        char cwd[4096];
        if (!GETCWD(cwd, sizeof(cwd))) {
            perror("pwd");
            return 1;
        }
        printf("%s\n", cwd);
        return 0;
    }

    if (strcmp(cmd->argv[0], "exit") == 0) {
        int code = 0;
        parse_exit_code(cmd, &code);
        if (in_parent && ctl) {
            ctl->should_exit = 1;
            ctl->exit_code = code;
        }
        return code;
    }

    return 1;
}

static int open_input_fd(const char *path) {
    int fd = OPEN(path, OPEN_READ_FLAGS);
    if (fd < 0) {
        perror(path);
    }
    return fd;
}

static int open_output_fd(const char *path, int append) {
    int flags = OPEN_WRITE_FLAGS | (append ? O_APPEND : O_TRUNC);
    int fd = OPEN(path, flags, OPEN_MODE);
    if (fd < 0) {
        perror(path);
    }
    return fd;
}

static int apply_redirections(const Command *cmd) {
    int fd;
    if (cmd->input_redir) {
        fd = open_input_fd(cmd->input_redir);
        if (fd < 0) {
            return -1;
        }
        if (DUP2(fd, STDIN_FD) < 0) {
            perror("dup2");
            CLOSE(fd);
            return -1;
        }
        CLOSE(fd);
    }

    if (cmd->output_redir) {
        fd = open_output_fd(cmd->output_redir, cmd->append_output);
        if (fd < 0) {
            return -1;
        }
        if (DUP2(fd, STDOUT_FD) < 0) {
            perror("dup2");
            CLOSE(fd);
            return -1;
        }
        CLOSE(fd);
    }
    return 0;
}

static int run_builtin_in_parent(Command *cmd, ShellControl *ctl) {
    int saved_stdin = -1;
    int saved_stdout = -1;
    int status;

    if (cmd->input_redir || cmd->output_redir) {
        saved_stdin = DUP(STDIN_FD);
        saved_stdout = DUP(STDOUT_FD);
        if (saved_stdin < 0 || saved_stdout < 0) {
            perror("dup");
            if (saved_stdin >= 0) {
                CLOSE(saved_stdin);
            }
            if (saved_stdout >= 0) {
                CLOSE(saved_stdout);
            }
            return 1;
        }

        if (apply_redirections(cmd) != 0) {
            DUP2(saved_stdin, STDIN_FD);
            DUP2(saved_stdout, STDOUT_FD);
            CLOSE(saved_stdin);
            CLOSE(saved_stdout);
            return 1;
        }
    }

    status = run_builtin(cmd, 1, ctl);
    fflush(stdout);
    fflush(stderr);

    if (saved_stdin >= 0 && saved_stdout >= 0) {
        DUP2(saved_stdin, STDIN_FD);
        DUP2(saved_stdout, STDOUT_FD);
        CLOSE(saved_stdin);
        CLOSE(saved_stdout);
    }

    return status;
}

static char *read_line(FILE *stream) {
    char *buf = NULL;
    size_t len = 0;
    size_t cap = 0;
    int ch;

    while ((ch = fgetc(stream)) != EOF) {
        if (len + 1 >= cap) {
            size_t new_cap = (cap == 0) ? 128 : cap * 2;
            char *next = realloc(buf, new_cap);
            if (!next) {
                perror("realloc");
                free(buf);
                return NULL;
            }
            buf = next;
            cap = new_cap;
        }
        if (ch == '\n') {
            break;
        }
        buf[len++] = (char)ch;
    }

    if (ch == EOF && len == 0) {
        free(buf);
        return NULL;
    }

    if (!buf) {
        buf = xstrdup("");
    } else {
        buf[len] = '\0';
    }
    return buf;
}

#ifdef _WIN32
static int jobvec_push(JobVec *jobs, HANDLE handle) {
    if (jobs->count == jobs->cap) {
        if (grow_buffer((void **)&jobs->items, &jobs->cap, sizeof(*jobs->items)) != 0) {
            return -1;
        }
    }
    jobs->items[jobs->count++] = handle;
    return 0;
}

static void jobvec_remove(JobVec *jobs, size_t index) {
    if (index >= jobs->count) {
        return;
    }
    jobs->items[index] = jobs->items[jobs->count - 1];
    jobs->count--;
}

static int build_spawn_argv(const Command *cmd, const char ***out_argv, const char **out_program) {
    const char **argv = NULL;
    size_t i;
    size_t extra = is_builtin(cmd) ? 2 : 0;
    size_t total = cmd->argc + extra + 1;

    argv = calloc(total + 1, sizeof(*argv));
    if (!argv) {
        perror("calloc");
        return -1;
    }

    if (is_builtin(cmd)) {
        argv[0] = g_program_path;
        argv[1] = "--builtin-run";
        for (i = 0; i < cmd->argc; i++) {
            argv[i + 2] = cmd->argv[i];
        }
        *out_program = g_program_path;
    } else {
        for (i = 0; i < cmd->argc; i++) {
            argv[i] = cmd->argv[i];
        }
        *out_program = cmd->argv[0];
    }
    *out_argv = argv;
    return 0;
}

static int spawn_command(const Command *cmd, int stdin_fd, int stdout_fd, intptr_t *out_proc) {
    const char **argv = NULL;
    const char *program = NULL;
    int saved_stdin = -1;
    int saved_stdout = -1;
    intptr_t proc = -1;
    int status = 1;

    if (build_spawn_argv(cmd, &argv, &program) != 0) {
        return 1;
    }

    saved_stdin = DUP(STDIN_FD);
    saved_stdout = DUP(STDOUT_FD);
    if (saved_stdin < 0 || saved_stdout < 0) {
        perror("dup");
        goto cleanup;
    }

    if (stdin_fd >= 0 && DUP2(stdin_fd, STDIN_FD) < 0) {
        perror("dup2");
        goto restore;
    }
    if (stdout_fd >= 0 && DUP2(stdout_fd, STDOUT_FD) < 0) {
        perror("dup2");
        goto restore;
    }

    proc = _spawnvp(_P_NOWAIT, program, argv);
    if (proc == -1) {
        perror(program);
        goto restore;
    }

    *out_proc = proc;
    status = 0;

restore:
    if (saved_stdin >= 0) {
        DUP2(saved_stdin, STDIN_FD);
        CLOSE(saved_stdin);
    }
    if (saved_stdout >= 0) {
        DUP2(saved_stdout, STDOUT_FD);
        CLOSE(saved_stdout);
    }
cleanup:
    free(argv);
    return status;
}

static void wait_and_close_processes(intptr_t *procs, size_t count, int *out_status) {
    size_t i;
    int status = 0;

    for (i = 0; i < count; i++) {
        DWORD exit_code = 1;
        HANDLE handle = (HANDLE)procs[i];
        if (!handle) {
            continue;
        }
        WaitForSingleObject(handle, INFINITE);
        GetExitCodeProcess(handle, &exit_code);
        if (i == count - 1) {
            status = (int)exit_code;
        }
        CloseHandle(handle);
    }

    if (out_status) {
        *out_status = status;
    }
}

static int execute_pipeline(Pipeline *pl, ShellControl *ctl) {
    intptr_t *procs = NULL;
    int prev_read = -1;
    size_t i;
    int status = 0;
    size_t started = 0;

    if (pl->count == 0) {
        return 0;
    }

    if (pl->count == 1 && !pl->background && is_builtin(&pl->cmds[0])) {
        return run_builtin_in_parent(&pl->cmds[0], ctl);
    }

    procs = calloc(pl->count, sizeof(*procs));
    if (!procs) {
        perror("calloc");
        return 1;
    }

    for (i = 0; i < pl->count; i++) {
        Command *cmd = &pl->cmds[i];
        int pipefd[2] = {-1, -1};
        int need_pipe = (i + 1 < pl->count);
        int input_fd = -1;
        int output_fd = -1;
        int child_stdin = -1;
        int child_stdout = -1;

        if (need_pipe && PIPE(pipefd) != 0) {
            perror("pipe");
            status = 1;
            break;
        }

        if (cmd->input_redir) {
            input_fd = open_input_fd(cmd->input_redir);
            if (input_fd < 0) {
                if (need_pipe) {
                    CLOSE(pipefd[0]);
                    CLOSE(pipefd[1]);
                }
                status = 1;
                break;
            }
            child_stdin = input_fd;
        } else if (prev_read >= 0) {
            child_stdin = prev_read;
        }

        if (cmd->output_redir) {
            output_fd = open_output_fd(cmd->output_redir, cmd->append_output);
            if (output_fd < 0) {
                if (need_pipe) {
                    CLOSE(pipefd[0]);
                    CLOSE(pipefd[1]);
                }
                if (input_fd >= 0) {
                    CLOSE(input_fd);
                }
                status = 1;
                break;
            }
            child_stdout = output_fd;
        } else if (need_pipe) {
            child_stdout = pipefd[1];
        }

        if (spawn_command(cmd, child_stdin, child_stdout, &procs[started]) != 0) {
            if (need_pipe) {
                CLOSE(pipefd[0]);
                CLOSE(pipefd[1]);
            }
            if (input_fd >= 0) {
                CLOSE(input_fd);
            }
            if (output_fd >= 0) {
                CLOSE(output_fd);
            }
            status = 1;
            break;
        }
        started++;

        if (prev_read >= 0) {
            CLOSE(prev_read);
        }
        prev_read = -1;

        if (input_fd >= 0) {
            CLOSE(input_fd);
        }
        if (output_fd >= 0) {
            CLOSE(output_fd);
        }

        if (need_pipe) {
            CLOSE(pipefd[1]);
            prev_read = pipefd[0];
        }
    }

    if (prev_read >= 0) {
        CLOSE(prev_read);
    }

    if (status != 0) {
        wait_and_close_processes(procs, started, NULL);
        free(procs);
        return status;
    }

    if (pl->background) {
        printf("[bg] started process %p\n", started > 0 ? (void *)procs[started - 1] : NULL);
        for (i = 0; i < started; i++) {
            if (jobvec_push(&g_jobs, (HANDLE)procs[i]) != 0) {
                CloseHandle((HANDLE)procs[i]);
            }
        }
        free(procs);
        return 0;
    }

    wait_and_close_processes(procs, started, &status);
    free(procs);
    return status;
}

static void reap_background_jobs(void) {
    size_t i = 0;
    while (i < g_jobs.count) {
        DWORD rc = WaitForSingleObject(g_jobs.items[i], 0);
        if (rc == WAIT_OBJECT_0) {
            CloseHandle(g_jobs.items[i]);
            jobvec_remove(&g_jobs, i);
            continue;
        }
        i++;
    }
}
#else
static int execute_pipeline(Pipeline *pl, ShellControl *ctl) {
    pid_t *pids = NULL;
    int prev_read = -1;
    size_t i;
    int status = 0;

    if (pl->count == 0) {
        return 0;
    }

    if (pl->count == 1 && !pl->background && is_builtin(&pl->cmds[0])) {
        return run_builtin_in_parent(&pl->cmds[0], ctl);
    }

    pids = calloc(pl->count, sizeof(*pids));
    if (!pids) {
        perror("calloc");
        return 1;
    }

    for (i = 0; i < pl->count; i++) {
        int pipefd[2] = {-1, -1};
        int need_pipe = (i + 1 < pl->count);
        pid_t pid;

        if (need_pipe && pipe(pipefd) < 0) {
            perror("pipe");
            status = 1;
            break;
        }

        pid = fork();
        if (pid < 0) {
            perror("fork");
            if (need_pipe) {
                close(pipefd[0]);
                close(pipefd[1]);
            }
            status = 1;
            break;
        }

        if (pid == 0) {
            signal(SIGINT, SIG_DFL);

            if (prev_read != -1) {
                if (dup2(prev_read, STDIN_FILENO) < 0) {
                    perror("dup2");
                    _exit(1);
                }
            }
            if (need_pipe) {
                if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
                    perror("dup2");
                    _exit(1);
                }
            }

            if (prev_read != -1) {
                close(prev_read);
            }
            if (need_pipe) {
                close(pipefd[0]);
                close(pipefd[1]);
            }

            if (apply_redirections(&pl->cmds[i]) != 0) {
                _exit(1);
            }

            if (pl->cmds[i].argc == 0) {
                _exit(0);
            }

            if (is_builtin(&pl->cmds[i])) {
                ShellControl child_ctl = {0, 0};
                int rc = run_builtin(&pl->cmds[i], 0, &child_ctl);
                _exit(rc & 0xff);
            }

            execvp(pl->cmds[i].argv[0], pl->cmds[i].argv);
            perror(pl->cmds[i].argv[0]);
            _exit(127);
        }

        pids[i] = pid;

        if (prev_read != -1) {
            close(prev_read);
        }
        prev_read = -1;

        if (need_pipe) {
            close(pipefd[1]);
            prev_read = pipefd[0];
        }
    }

    if (prev_read != -1) {
        close(prev_read);
    }

    if (status != 0) {
        for (i = 0; i < pl->count; i++) {
            if (pids[i] > 0) {
                waitpid(pids[i], NULL, 0);
            }
        }
        free(pids);
        return status;
    }

    if (pl->background) {
        printf("[bg] started pid %ld\n", (long)pids[pl->count - 1]);
    } else {
        int wstatus = 0;
        for (i = 0; i < pl->count; i++) {
            if (waitpid(pids[i], &wstatus, 0) < 0) {
                perror("waitpid");
                status = 1;
            } else if (i == pl->count - 1) {
                if (WIFEXITED(wstatus)) {
                    status = WEXITSTATUS(wstatus);
                } else if (WIFSIGNALED(wstatus)) {
                    status = 128 + WTERMSIG(wstatus);
                }
            }
        }
    }

    free(pids);
    return status;
}

static void reap_background_jobs(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
}
#endif

int main(int argc, char **argv) {
    ShellControl ctl = {0, 0};

#ifdef _WIN32
    if (GetModuleFileNameA(NULL, g_program_path, sizeof(g_program_path)) == 0) {
        strncpy(g_program_path, argv[0], sizeof(g_program_path) - 1);
        g_program_path[sizeof(g_program_path) - 1] = '\0';
    }

    if (argc > 2 && strcmp(argv[1], "--builtin-run") == 0) {
        Command cmd;
        int i;
        command_init(&cmd);
        for (i = 2; i < argc; i++) {
            if (command_push_arg(&cmd, argv[i]) != 0) {
                command_free(&cmd);
                return 1;
            }
        }
        if (cmd.argc == 0) {
            command_free(&cmd);
            return 1;
        }
        ctl.exit_code = run_builtin(&cmd, 0, &ctl);
        command_free(&cmd);
        return ctl.exit_code;
    }
#endif

    signal(SIGINT, SIG_IGN);

    while (1) {
        char *line;
        StrVec tokens = {0};
        Pipeline pl = {0};

        reap_background_jobs();
        printf("myshell> ");
        fflush(stdout);

        line = read_line(stdin);
        if (!line) {
            if (feof(stdin)) {
                putchar('\n');
                break;
            }
            perror("read_line");
            continue;
        }

        if (line[0] == '\0') {
            free(line);
            continue;
        }

        if (tokenize_line(line, &tokens) != 0) {
            free(line);
            strvec_free(&tokens);
            continue;
        }

        if (parse_pipeline(&tokens, &pl) != 0) {
            free(line);
            strvec_free(&tokens);
            pipeline_free(&pl);
            continue;
        }

        execute_pipeline(&pl, &ctl);

        free(line);
        strvec_free(&tokens);
        pipeline_free(&pl);

        if (ctl.should_exit) {
            break;
        }
    }

#ifdef _WIN32
    while (g_jobs.count > 0) {
        CloseHandle(g_jobs.items[g_jobs.count - 1]);
        g_jobs.count--;
    }
    free(g_jobs.items);
#endif
    return ctl.exit_code;
}
