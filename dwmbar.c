/* See LICENSE file for copyright and license details. */

#define _GNU_SOURCE
#define __STDC_WANT_LIB_EXT1__ 1
#include <X11/Xlib.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wordexp.h>

#include "util.h"

typedef struct {
    char *name;
    char *command;
    unsigned int interval;
} Block;

typedef struct {
    char *block_name;
    char *command;
    char *filter;
    bool oneshot;
} Service;

/* configuration */

#include "config.h"

/* definitions */

#define BAR_LEN 700
/* compile time check for block length */
struct BlockLenCheck {
    char block_longer_than_bar[BLOCK_OUTPUT_LEN > BAR_LEN ? -1 : 1];
};

#define BLOCKS_AMOUNT (sizeof(blocks) / sizeof(blocks[0]))
#define EMPTY_BLOCK_SIZE (sizeof(empty_block) / sizeof(empty_block[0]))

#define BLOCK_CMD_LEN 255
#define FULL_CMD_LEN (PATH_MAX + BLOCK_CMD_LEN)
#define FIFO_BUFFER_LEN 255

/* logging */
#define UPDATER_LOG "updater: "

/* errors */
#define EREADFAILED 1
#define EREADFILTERED 2

/* variables */

/* status bar */
static char old_status[BAR_LEN + 1];
static char new_status[BAR_LEN + 1];
static pthread_mutex_t update_status_lock = PTHREAD_MUTEX_INITIALIZER;

/* blocks */
static char blocks_path[PATH_MAX];
static char blocks_cache[BLOCKS_AMOUNT][BLOCK_OUTPUT_LEN + 1];
static char current_command[FULL_CMD_LEN + 1];
static pthread_mutex_t run_command_lock = PTHREAD_MUTEX_INITIALIZER;

/* X11 */
static Display *dpy;
static int screen;
static Window root_window;

/* periodic_updater */
static pthread_t updater_thread_id;
static int updater_pipe[2];

/* signals */
static sigset_t default_sigset;
static int is_restart = 0;

/* execution flow */
volatile sig_atomic_t is_running = 1;

/* function declarations */

/* status bar */
static void update_status_buffer(void);
static void set_x11_status(char *status);

/* blocks */
static bool expand_blocks_path(void);
static void run_block_command(int block_index, int button);
static int get_block_index(const char *name);

/* periodic updater */
static void *periodic_updater(void *vargp);
static bool start_updater(void);
static void cleanup_updater(void);

#ifdef USE_SERVICES

/* definitions */
#define SERVICES_AMOUNT (sizeof(services) / sizeof(services[0]))
#define SERVICE_READ_BUFFER_LEN 511
#define SERVICE_LOG "service <%s>: "

typedef struct {
    const Service *service;
    int pipe_fd;
} ServiceThreadArgs;

typedef struct {
    const int block_index;
    const int pipe_fd;
    const char *command;
    const char *filter;

    char *read_buffer;
    int filter_len;
    pid_t pid;
    int process_fd;
} ServiceContext;

/* variables */
static pthread_t services_thread_ids[SERVICES_AMOUNT];
static int services_pipes[SERVICES_AMOUNT][2];
static ServiceThreadArgs services_args[SERVICES_AMOUNT];

/* function declarations */
static void *run_service(void *vargp);
static void run_oneshot_service(ServiceContext *ctx);
static void run_continuous_service(ServiceContext *ctx);
static int read_from_service(ServiceContext *ctx);
static bool is_service_message_filtered(const char *message, const char *filter, int filter_len);
static void stop_service(ServiceContext *ctx);
static bool start_services(void);
static void cleanup_service(int index);

#endif /* USE_SERVICES */

/* signals */
static void signal_handler(int signum);
static void restart_handler(int signum);
static bool setup_signals(void);

/* fifo */
static bool create_fifo(void);
static int open_fifo(void);
static int remove_fifo_if_exists(void);
static int read_from_fifo(int fifo_fd, char *fifo_buffer, sigset_t *sigset);

/* commands */
static int parse_command(char *in, char *out, int *button);
static void handle_commands_from_fifo(char *fifo_buffer, char *block_name_buffer);

/* execution flow */
static bool setup(void);
static void run(void);
static void cleanup(void);

/* logging */
static void log_log(const char *level, FILE *f, const char *fmt, ...);
#ifdef NDEBUG
#define log_debug(...) ((void)0)
#else
#define log_debug(...) log_log("DEBUG", stdout, __VA_ARGS__)
#endif
#define log_info(...) log_log("INFO ", stdout, __VA_ARGS__)
#define log_warn(...) log_log("WARN ", stderr, __VA_ARGS__)
#define log_error(...) log_log("ERROR", stderr, __VA_ARGS__)

/* function implementations */

/* status bar */

void update_status_buffer(void) {
    pthread_mutex_lock(&update_status_lock);

    /* position where to start writing */
    int k = 0;
    int delimiter_width = with_spaces ? 4 : 2;
    /* leave space for last \0 */
    for (size_t i = 0; i < BLOCKS_AMOUNT && k < BAR_LEN - 1; i++) {
        /* check i > 0 to skip first block */
        if (i && k + delimiter_width < BAR_LEN - 1) {
            if (with_spaces) new_status[k++] = ' ';
            if (delimiter) new_status[k++] = delimiter;
            new_status[k++] = '\n';
            if (with_spaces) new_status[k++] = ' ';
        }

        append_buffer(new_status + k, blocks_cache[i], BAR_LEN - k - 1);
        k = strlen(new_status);
    }

    /* if new status equals to old then do not update*/
    if (!strcmp(new_status, old_status)) {
        /* clear new status */
        reset_buffer(new_status, BAR_LEN);

        pthread_mutex_unlock(&update_status_lock);
        return;
    }

    /* clear and reset old status */
    reset_buffer(old_status, BAR_LEN);
    copy_buffer(old_status, new_status, BAR_LEN);

    /* update status */
    /* log_debug("new status: >>>%s<<<", new_status); */
    set_x11_status(new_status);

    /* clear new status */
    reset_buffer(new_status, BAR_LEN);

    pthread_mutex_unlock(&update_status_lock);
}

void set_x11_status(char *status) {
    if (!(dpy = XOpenDisplay(NULL))) {
        log_error("cannot open display");
        is_running = 0;
        return;
    }
    screen = DefaultScreen(dpy);
    root_window = RootWindow(dpy, screen);
    XStoreName(dpy, root_window, status);
    XCloseDisplay(dpy);
}

/* blocks */

/* expands and resolves blocks path with environment variables */
bool expand_blocks_path(void) {
    const char *prefix = BLOCKSPREFIX;
    wordexp_t exp_result;
    char resolved_path[PATH_MAX] = {0};

    /* expand environment variables */
    switch (wordexp(prefix, &exp_result, 0)) {
    case 0: /* Success */
        break;
    case WRDE_NOSPACE:
        wordfree(&exp_result);
        log_error("wordexp: Out of memory while expanding '%s'", prefix);
        return false;
    default:
        log_error("failed to expand environment variables in '%s'", prefix);
        return false;
    }

    /* verify we got exactly one expansion result */
    if (exp_result.we_wordc != 1) {
        log_error("invalid path expansion for '%s' (got %zu results)", prefix, exp_result.we_wordc);
        wordfree(&exp_result);
        return false;
    }

    /* get absolute path */
    if (realpath(exp_result.we_wordv[0], resolved_path) == NULL) {
        log_error("failed to resolve blocks path '%s' -> '%s': %s", prefix, exp_result.we_wordv[0], strerror(errno));
        wordfree(&exp_result);
        return false;
    }

    copy_buffer(blocks_path, resolved_path, PATH_MAX);
    wordfree(&exp_result);
    return true;
}

/* opens process *current_command and stores output in *output */
void run_block_command(int block_index, int button) {
    pthread_mutex_lock(&run_command_lock);

    const Block *block = &blocks[block_index];
    char *output = blocks_cache[block_index];

    reset_buffer(output, BLOCK_OUTPUT_LEN);
    reset_buffer(current_command, FULL_CMD_LEN);

    copy_buffer(output, empty_block, EMPTY_BLOCK_SIZE);

    FILE *command_file;

    /* build command path directly into current_command */
    snprintf(current_command, FULL_CMD_LEN, "%s/%s", blocks_path, block->command);

    /* verify command exists and is executable */
    if (access(current_command, X_OK) != 0) {
        log_error("block command not executable: %s", current_command);
        pthread_mutex_unlock(&run_command_lock);
        return;
    }

    if (button) {
        snprintf(current_command, FULL_CMD_LEN, "BLOCK_BUTTON=%d %s/%s", button, blocks_path, block->command);
    } else {
        snprintf(current_command, FULL_CMD_LEN, "%s/%s", blocks_path, block->command);
    }

    log_debug("executing command: '%s'", current_command);
    if (!(command_file = popen(current_command, "re"))) {
        log_error("failed to execute: '%s'", current_command);
        pthread_mutex_unlock(&run_command_lock);
        return;
    }

    /* FIXME: blocking call, thread hangs */
    if (fgets(output, BLOCK_OUTPUT_LEN, command_file)) {
        int new_size = remove_from_buffer(output, '\n');
        output[new_size] = '\0';
    } else {
        log_error("fgets() failed to read output of command '%s':", current_command);
    }

    int status = pclose(command_file);
    if (status < 0) {
        log_error("pclose() failed for command '%s':", current_command);
    } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        log_error("command '%s' exited with status %d", current_command, WEXITSTATUS(status));
    }

    pthread_mutex_unlock(&run_command_lock);
}

int get_block_index(const char *name) {
    for (size_t i = 0; i < BLOCKS_AMOUNT; i++) {
        if (strcmp(blocks[i].name, name) == 0) return i;
    }

    return -1;
}

/* periodic updater */

void *periodic_updater(void *vargp) {
    /* suppress warn */
    (void)vargp;

    const Block *current_block;
    unsigned long time = 0;

    while (is_running) {
        for (size_t i = 0; i < BLOCKS_AMOUNT; i++) {
            current_block = blocks + i;
            if (time % current_block->interval == 0) {
                run_block_command(i, 0);
            }
        }
        update_status_buffer();

        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(updater_pipe[0], &read_fds);
        struct timeval timeout = {1, 0}; /* 1s */

        int retval = select(updater_pipe[0] + 1, &read_fds, NULL, NULL, &timeout);
        if (retval < 0) {
            if (errno == EINTR)
                log_debug(UPDATER_LOG "select() caught signal:");
            else
                log_error(UPDATER_LOG "select() failed:");
            return NULL;
        } else if (retval) {
            log_debug(UPDATER_LOG "received message to stop");
            return NULL;
        }

        time++;
    }

    return NULL;
}

bool start_updater(void) {
    if (pipe2(updater_pipe, O_CLOEXEC) < 0) {
        log_error(UPDATER_LOG "pipe2() failed:");
        return false;
    }

    log_debug(UPDATER_LOG "pipe2() created: [%d,%d]", updater_pipe[0], updater_pipe[1]);

    if (pthread_create(&updater_thread_id, NULL, &periodic_updater, NULL)) {
        log_error(UPDATER_LOG "pthread_create() failed");
        return false;
    }

    return true;
}

void cleanup_updater(void) {
    log_debug(UPDATER_LOG "cleaning up, pipe [%d,%d]", updater_pipe[0], updater_pipe[1]);
    write(updater_pipe[1], "", 1);
    pthread_join(updater_thread_id, NULL);

    close(updater_pipe[0]);
    close(updater_pipe[1]);
    log_debug(UPDATER_LOG "clean up finished");
}

/* services */
#ifdef USE_SERVICES
void *run_service(void *vargp) {
    const ServiceThreadArgs *args = vargp;
    char read_buffer[SERVICE_READ_BUFFER_LEN + 1];
    ServiceContext ctx = {
        .block_index = get_block_index(args->service->block_name),
        .pipe_fd = args->pipe_fd,
        .command = args->service->command,
        .filter = args->service->filter,

        .read_buffer = read_buffer,
    };

    log_info(SERVICE_LOG "starting for block '%s'", ctx.command, blocks[ctx.block_index].name);

    if (ctx.filter) {
        ctx.filter_len = strlen(ctx.filter);
        log_info(SERVICE_LOG "set filter to '%s'", ctx.command, ctx.filter);
    }

    if (args->service->oneshot)
        run_oneshot_service(&ctx);
    else
        run_continuous_service(&ctx);

    return NULL;
}

void run_oneshot_service(ServiceContext *ctx) {
    while (is_running) {
        process_open(ctx->command, &ctx->process_fd, &ctx->pid);
        if (ctx->pid == -1) {
            log_error(SERVICE_LOG "failed to run:", ctx->command);
            return;
        }

        log_debug(SERVICE_LOG "pid: %d", ctx->command, ctx->pid);

        if (!read_from_service(ctx)) {
            run_block_command(ctx->block_index, 0);
            update_status_buffer();
        }

        stop_service(ctx);
    }
}

void run_continuous_service(ServiceContext *ctx) {
    process_open(ctx->command, &ctx->process_fd, &ctx->pid);
    if (ctx->pid == -1) {
        log_error(SERVICE_LOG "failed to run:", ctx->command);
        return;
    }

    log_debug(SERVICE_LOG "pid: %d", ctx->command, ctx->pid);

    while (is_running) {
        int read_code = read_from_service(ctx);
        if (!read_code) {
            run_block_command(ctx->block_index, 0);
            update_status_buffer();
        } else if (read_code == EREADFAILED) {
            /* TODO: respawn on EOF (only when is_running) */
            stop_service(ctx);
            return;
        }
        /* EREADFILTERED falls through, no refresh */
    }
}

bool is_service_message_filtered(const char *message, const char *filter, int filter_len) {
    assert(filter);

    const char *msg_start = message;
    const char *msg_end;
    while ((msg_end = strchr(msg_start, '\n')) != NULL) {
        size_t msg_len = msg_end - msg_start;
        if (msg_len && !memmem(msg_start, msg_len, filter, filter_len)) {
            return false;
        }
        msg_start = msg_end + 1;
    }
    if (*msg_start != '\0') {
        size_t msg_len = strlen(msg_start);
        if (msg_len && !memmem(msg_start, msg_len, filter, filter_len)) {
            return false;
        }
    }

    return true;
}

/* Return:
 * 0 - successful read
 * EREADFAILED - service failed, stopped or got EOF
 * EREADFILTERED - message filtered
 */
int read_from_service(ServiceContext *ctx) {
    int nfds = (ctx->process_fd > ctx->pipe_fd ? ctx->process_fd : ctx->pipe_fd) + 1;
    fd_set read_fds;

    FD_ZERO(&read_fds);
    FD_SET(ctx->process_fd, &read_fds);
    FD_SET(ctx->pipe_fd, &read_fds);

    /* TODO: handle signals for the child processes */
    log_debug(SERVICE_LOG "wait for pipe read: select()", ctx->command);
    if (select(nfds, &read_fds, NULL, NULL, NULL) < 0) {
        /* EINTR is rare: signals land on the main thread's pselect() */
        /* all handled signals set is_running = 0, so a signal means shutdown */
        if (errno == EINTR)
            log_debug(SERVICE_LOG "select() caught signal", ctx->command);
        else
            log_error(SERVICE_LOG "select() failed:", ctx->command);
        return EREADFAILED;
    }

    log_debug(SERVICE_LOG "processing select() result", ctx->command);
    if (FD_ISSET(ctx->process_fd, &read_fds)) {
        log_debug(SERVICE_LOG "ready to read", ctx->command);

        int nread = read(ctx->process_fd, ctx->read_buffer, SERVICE_READ_BUFFER_LEN);
        /* TODO: handle multiple read failed to not run infinitely */
        if (nread < 0) {
            log_error(SERVICE_LOG "read() failed:", ctx->command);
            return EREADFAILED;
        } else if (nread == 0) {
            log_debug(SERVICE_LOG "read() received EOF", ctx->command);
            return EREADFAILED;
        }

        ctx->read_buffer[nread] = '\0';
        log_debug(SERVICE_LOG "message: %s", ctx->command, ctx->read_buffer);

        if (ctx->filter && is_service_message_filtered(ctx->read_buffer, ctx->filter, ctx->filter_len)) {
            log_debug(SERVICE_LOG "read() message filtered", ctx->command);
            return EREADFILTERED;
        }
        return 0;

    } else if (FD_ISSET(ctx->pipe_fd, &read_fds)) {
        log_debug(SERVICE_LOG "read() received stop", ctx->command);
        return EREADFAILED;
    }

    assert(false && "unreachable read condition");
    log_error(SERVICE_LOG "unreachable read condition", ctx->command);
    return EREADFAILED;
}

void stop_service(ServiceContext *ctx) {
    /* close process output pipe */
    log_debug(SERVICE_LOG "closing output pipe", ctx->command);
    if (close(ctx->process_fd) < 0) log_warn(SERVICE_LOG "close() failed for output pipe:", ctx->command);

    /* finish process */
    log_debug(SERVICE_LOG "sending signal to terminate", ctx->command);
    if (kill(ctx->pid, SIGTERM) < 0) log_error(SERVICE_LOG "kill() with SIGTERM failed:", ctx->command);

    /* wait for process */
    log_debug(SERVICE_LOG "waiting for process to terminate", ctx->command);

    /* wait up to 1 seconds for graceful termination */
    struct timespec delay = {0, 100000};
    for (int i = 0; i < 10; i++) {
        if (waitpid(ctx->pid, NULL, WNOHANG) > 0) {
            log_debug(SERVICE_LOG "service stopped", ctx->command);
            return;
        }
        nanosleep(&delay, NULL);
    }

    /* force kill if still running */
    if (waitpid(ctx->pid, NULL, WNOHANG) == 0) {
        if (kill(ctx->pid, SIGKILL) < 0 && errno != ESRCH)
            log_warn(SERVICE_LOG "kill() with SIGKILL failed:", ctx->command);
        waitpid(ctx->pid, NULL, 0);
    }

    log_debug(SERVICE_LOG "service stopped", ctx->command);
}

bool start_services(void) {
    int started = 0;
    for (size_t i = 0; i < SERVICES_AMOUNT; i++) {
        if (pipe2(services_pipes[i], O_CLOEXEC) < 0) {
            log_error(SERVICE_LOG "pipe2() failed:", services[i].command);
            break;
        }

        log_debug(SERVICE_LOG "pipe2() created: [%d,%d]", /**/
                  services[i].command, services_pipes[i][0], services_pipes[i][1]);
        services_args[i].service = &services[i];
        services_args[i].pipe_fd = services_pipes[i][0];
    }

    /* split to two cycles, because when tried to create a pipe and a thread in a single iteration,
     * a weird problem appears: during stop_service, the last service is not receiving a stop signal from select().
     * not sure, why though
     */

    for (size_t i = 0; i < SERVICES_AMOUNT; i++) {
        if (pthread_create(&services_thread_ids[i], NULL, &run_service, (void *)&services_args[i])) {
            log_error(SERVICE_LOG "pthread_create() failed", services[i].command);
            break;
        }

        started++;
    }

    if (started != SERVICES_AMOUNT) {
        for (int i = 0; i < started; i++)
            cleanup_service(i);

        return false;
    }

    return true;
}

void cleanup_service(int index) {
    const char *command = services[index].command;

    log_debug(SERVICE_LOG "cleaning up, pipe [%d,%d]", command, services_pipes[index][0], services_pipes[index][1]);
    write(services_pipes[index][1], "", 1);

    log_debug(SERVICE_LOG "joining thread...", command);
    pthread_join(services_thread_ids[index], NULL);

    log_info(SERVICE_LOG "stopped", command);

    close(services_pipes[index][0]);
    close(services_pipes[index][1]);
    log_debug(SERVICE_LOG "clean up finished", command);
}

#endif /* USE_SERVICES */

/* signals */

void signal_handler(int signum) {
    /* FIXME: get rid of fprintf */
    /* https://stackoverflow.com/questions/16891019/how-to-avoid-using-printf-in-a-signal-handler */
    log_info("caught signal %d (%s), stopping...", signum, strsignal(signum));
    is_running = 0;
}

void restart_handler(int signum) {
    is_restart = 1;
    signal_handler(signum);
}

bool setup_signals(void) {
    /* install signal handlers */
    struct sigaction sa_exit;
    sa_exit.sa_handler = signal_handler;
    sa_exit.sa_flags = 0;
    sigemptyset(&sa_exit.sa_mask);
    /* dmw is finishing */
    sigaction(SIGHUP, &sa_exit, NULL);
    /* kill -9 */
    sigaction(SIGINT, &sa_exit, NULL);
    /* kill */
    sigaction(SIGTERM, &sa_exit, NULL);

    /* install SIGUSR1 for restarting */
    struct sigaction sa_restart;
    sa_restart.sa_handler = restart_handler;
    sa_restart.sa_flags = 0;
    sigemptyset(&sa_restart.sa_mask);
    /* kill -USR1 */
    sigaction(SIGUSR1, &sa_restart, NULL);

    /* block signals */
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGHUP);
    sigaddset(&sigset, SIGINT);
    sigaddset(&sigset, SIGTERM);
    sigaddset(&sigset, SIGUSR1);

    /* sigprocmask for multithreaded app */
    if (pthread_sigmask(SIG_BLOCK, &sigset, &default_sigset)) {
        log_error("pthread_sigmask() failed:");
        return false;
    }

    return true;
}

/* fifo */

bool create_fifo(void) {
    /* create fifo */
    if (mkfifo(fifo_path, 0622) < 0) {
        log_error("mkfifo() failed:");
        return false;
    }
    return true;
}

int open_fifo(void) {
    /* https://stackoverflow.com/questions/21468856/check-if-file-is-a-named-pipe-fifo-in-c#comment32401662_21468960 */

    int fifo_fd = -1;

    /* open fifo in non-block mode to check type */
    if ((fifo_fd = open(fifo_path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0) {
        log_error("open() FIFO failed:");
        return -1;
    }

    /* read fifo stats */
    struct stat fifo_stat;
    if (fstat(fifo_fd, &fifo_stat) < 0) {
        log_error("fstat() FIFO failed:");
        return -1;
    }

    /* check that file is fifo */
    if (!S_ISFIFO(fifo_stat.st_mode)) {
        log_error("given file is not FIFO");
        return -1;
    }

    return fifo_fd;
}

int remove_fifo_if_exists(void) {
    if (unlink(fifo_path) == 0) {
        log_debug("removed FIFO");
        return true;
    }

    if (errno != ENOENT) {
        log_error("unlink() failed:");
        return false;
    }

    /* FIFO didn't exist, nothing to do */
    return true;
}

int read_from_fifo(int fifo_fd, char *fifo_buffer, sigset_t *sigset) {
    fd_set read_fds;

    FD_ZERO(&read_fds);
    FD_SET(fifo_fd, &read_fds);

    log_debug("wait for FIFO read: pselect()");
    if (pselect(fifo_fd + 1, &read_fds, NULL, NULL, NULL, sigset) < 0) {
        /* all handled signals set is_running = 0, so a signal means shutdown */
        if (errno == EINTR)
            log_debug("pselect() caught signal");
        else
            log_error("pselect() failed:");
        return -1;
    }

    int nread = read(fifo_fd, fifo_buffer, FIFO_BUFFER_LEN);
    if (nread < 0) {
        log_error("read() from FIFO failed:");
        return -1;
    } else if (nread == 0) {
        log_warn("read() from FIFO got EOF");
        return nread;
    }

    return nread;
}

/* commands */

int parse_command(char *in, char *out, int *button) {
    /* indeces for in/out */
    int i = 0, o = 0;

    /* skipping any leading spaces */
    while (in[i] == ' ')
        i++;

    /* copy command til encounter '\0', newline or space */
    while (in[i] != '\0' && in[i] != '\n' && in[i] != ' ') {
        out[o] = in[i];
        i++;
        o++;
    }
    /* set ending for command */
    out[o] = '\0';

    /* set button to zero by default */
    *button = 0;
    /* if we read til space, it means next will be either button, trash, newline or \0 */
    if (in[i] == ' ') {
        i++;
        *button = strtol(in + i, NULL, 10);
    }

    /* shifting til newline or \0 if it's still not found */
    while (in[i] != '\0' && in[i] != '\n')
        i++;

    /* if we found newline - shift to the next symbol, it's either next command or \0 */
    if (in[i] == '\n') i++;

    /* return amount of bytes til new command */
    return i;
}

void handle_commands_from_fifo(char *fifo_buffer, char *block_name_buffer) {
    char *next_command = fifo_buffer;
    int button = 0;

    while (*next_command != '\0') {
        next_command += parse_command(next_command, block_name_buffer, &button);
        if (strlen(block_name_buffer)) {
            log_debug("FIFO command: '%s %d'", block_name_buffer, button);
        } else {
            log_warn("FIFO command is empty");
            continue;
        }

        int block_index;
        if (is_number(block_name_buffer, FIFO_BUFFER_LEN)) {
            /* used for direct clicks on bar */
            char *endptr;
            block_index = strtol(block_name_buffer, &endptr, 10);
            if (endptr == block_name_buffer || /* No digits parsed */
                *endptr != '\0' ||             /* Extra characters after number */
                block_index < 1 || block_index > (int)BLOCKS_AMOUNT) {
                log_error("invalid block index: %d", block_index);
                return;
            }
            /* input block starts with 1, not 0, so we decrease it */
            block_index--;
        } else {
            /* used for updates coming from pipe */
            block_index = get_block_index(block_name_buffer);
            if (block_index == -1) {
                log_error("invalid block name: %s", block_name_buffer);
                return;
            }
        }

        run_block_command(block_index, button);
        update_status_buffer();
    }
}

/* execution flow */

bool setup(void) {
    /* expand and validate blocks path */
    if (!expand_blocks_path()) return false;

    /* verify blocks directory exists */
    struct stat st;
    if (stat(blocks_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        log_error("blocks directory does not exist: %s", blocks_path);
        return false;
    }

    /* create fifo */
    remove_fifo_if_exists();
    if (!create_fifo()) return false;

    /* start threads */
    if (!start_updater()) return false;
#ifdef USE_SERVICES
    if (!start_services()) return false;
#endif /* USE_SERVICES */

    /* setup signals after starting threads to not mess with their sigmask*/
    if (!setup_signals()) return false;

    return true;
}

void cleanup(void) {
    log_debug("cleaning up...");

    /* sigprocmask for multithreaded app */
    pthread_sigmask(SIG_SETMASK, &default_sigset, 0);

#ifdef USE_SERVICES
    for (size_t i = 0; i < SERVICES_AMOUNT; i++)
        cleanup_service(i);
#endif /* USE_SERVICES */

    cleanup_updater();

    remove_fifo_if_exists();

    pthread_mutex_destroy(&run_command_lock);
    pthread_mutex_destroy(&update_status_lock);

    log_debug("clean up finished");
}

void run(void) {
    char fifo_buffer[FIFO_BUFFER_LEN + 1] = {0};
    char block_name_buffer[FIFO_BUFFER_LEN + 1] = {0};

    while (is_running) {
        log_debug("opening FIFO...");

        int fifo_fd = -1;
        if ((fifo_fd = open_fifo()) < 0) {
            log_error("failed to create FIFO");
            break;
        }

        log_debug("reading FIFO...");

        while (is_running) {
            reset_buffer(fifo_buffer, FIFO_BUFFER_LEN);
            reset_buffer(block_name_buffer, FIFO_BUFFER_LEN);

            if (read_from_fifo(fifo_fd, fifo_buffer, &default_sigset) <= 0) break;
            handle_commands_from_fifo(fifo_buffer, block_name_buffer);
        }

        log_debug("closing FIFO...");

        if (close(fifo_fd) < 0) {
            log_error("close() FIFO failed:");
            break;
        }
    }
}

/* logging */
void log_log(const char *level, FILE *f, const char *fmt, ...) {
    static char current_time[20];
    get_current_time(current_time, 20);

    /* not thread safe logging */
    /* TODO: flockfile/funlockfile? */
    fprintf(f, "%s dwmbar(%s): ", current_time, level);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);

    if (f == stderr && fmt[0] && fmt[strlen(fmt) - 1] == ':') {
        fputc(' ', f);
        perror(NULL);
    } else {
        fputc('\n', f);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp("-v", argv[1])) {
        fprintf(stdout, "dwmbar-" VERSION);
        return EXIT_SUCCESS;
    } else if (argc != 1) {
        fprintf(stdout, "usage: dwmbar [-v]");
        return EXIT_SUCCESS;
    }

    log_info("FIFO file: %s", fifo_path);
    if (!setup()) {
        log_error("setup failed");
        return EXIT_FAILURE;
    }

    run();
    cleanup();

    if (is_restart) {
        log_info("restarting...");
        execvp(argv[0], argv);
    }

    return EXIT_SUCCESS;
}
