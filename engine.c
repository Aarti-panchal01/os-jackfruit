/*
 * engine.c — Multi-Container Runtime Supervisor
 *
 * Usage:
 *   sudo ./engine supervisor <rootfs-base>        # start supervisor daemon
 *   sudo ./engine start  <name> <rootfs> <cmd> [args] [--soft-mib N] [--hard-mib N]
 *   sudo ./engine run    <name> <rootfs> <cmd> [args]
 *   sudo ./engine ps
 *   sudo ./engine logs   <name>
 *   sudo ./engine stop   <name>
 *
 * Author: Aarti Panchal — PES2UG24AM005
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sched.h>
#include <stdarg.h>
#include "monitor_ioctl.h"

/* ------------------------------------------------------------------ */
/* Constants                                                            */
/* ------------------------------------------------------------------ */
#define MAX_CONTAINERS   32
#define LOG_DIR          "/tmp/jackfruit-logs"
#define SOCKET_PATH      "/tmp/jackfruit-supervisor.sock"
#define STACK_SIZE       (1024 * 1024)   /* 1 MiB clone stack */
#define LOG_BUF_SLOTS    256
#define LOG_BUF_SLOT_SZ  4096

/* ------------------------------------------------------------------ */
/* Container state                                                      */
/* ------------------------------------------------------------------ */
typedef enum {
    CS_NONE = 0,
    CS_STARTING,
    CS_RUNNING,
    CS_STOPPED,
    CS_KILLED,
    CS_HARD_LIMIT_KILLED
} container_state_t;

static const char *state_str(container_state_t s) {
    switch (s) {
        case CS_STARTING:          return "starting";
        case CS_RUNNING:           return "running";
        case CS_STOPPED:           return "stopped";
        case CS_KILLED:            return "killed";
        case CS_HARD_LIMIT_KILLED: return "oom-killed";
        default:                   return "none";
    }
}

typedef struct {
    char              name[64];
    pid_t             host_pid;
    time_t            start_time;
    container_state_t state;
    long              soft_mib;
    long              hard_mib;
    char              log_path[256];
    int               exit_status;
    int               pipe_fd;       /* read-end of container stdout/stderr pipe */
    pthread_t         log_thread;
    int               used;
} container_t;

/* ------------------------------------------------------------------ */
/* Bounded log buffer (producer-consumer)                              */
/* ------------------------------------------------------------------ */
typedef struct {
    char   slots[LOG_BUF_SLOTS][LOG_BUF_SLOT_SZ];
    char   tags[LOG_BUF_SLOTS][64];      /* which container log file */
    int    head, tail, count;
    pthread_mutex_t mutex;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
    int    shutdown;
} log_buffer_t;

static log_buffer_t g_logbuf;

/* ------------------------------------------------------------------ */
/* Global supervisor state                                              */
/* ------------------------------------------------------------------ */
static container_t   g_containers[MAX_CONTAINERS];
static pthread_mutex_t g_containers_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int  g_running = 1;
static int           g_monitor_fd = -1;   /* /dev/container_monitor */

/* ------------------------------------------------------------------ */
/* Logging helpers                                                      */
/* ------------------------------------------------------------------ */
static void supervisor_log(const char *fmt, ...)
{
    va_list ap;
    char buf[512];
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    char ts[32];
    strftime(ts, sizeof(ts), "%H:%M:%S", tm);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[supervisor %s] %s\n", ts, buf);
}

/* ------------------------------------------------------------------ */
/* Bounded buffer operations                                            */
/* ------------------------------------------------------------------ */
static void logbuf_init(void)
{
    memset(&g_logbuf, 0, sizeof(g_logbuf));
    pthread_mutex_init(&g_logbuf.mutex, NULL);
    pthread_cond_init(&g_logbuf.not_empty, NULL);
    pthread_cond_init(&g_logbuf.not_full, NULL);
}

/* Producer: called from per-container reader threads */
static void logbuf_push(const char *tag, const char *data, int len)
{
    pthread_mutex_lock(&g_logbuf.mutex);
    while (g_logbuf.count == LOG_BUF_SLOTS && !g_logbuf.shutdown)
        pthread_cond_wait(&g_logbuf.not_full, &g_logbuf.mutex);

    if (g_logbuf.shutdown) {
        pthread_mutex_unlock(&g_logbuf.mutex);
        return;
    }

    int sz = len < (int)sizeof(g_logbuf.slots[0]) - 1 ?
             len : (int)sizeof(g_logbuf.slots[0]) - 1;
    memcpy(g_logbuf.slots[g_logbuf.tail], data, sz);
    g_logbuf.slots[g_logbuf.tail][sz] = '\0';
    strncpy(g_logbuf.tags[g_logbuf.tail], tag,
            sizeof(g_logbuf.tags[0]) - 1);
    g_logbuf.tail = (g_logbuf.tail + 1) % LOG_BUF_SLOTS;
    g_logbuf.count++;

    pthread_cond_signal(&g_logbuf.not_empty);
    pthread_mutex_unlock(&g_logbuf.mutex);
}

/* Consumer thread: drains buffer and writes to log files */
static void *log_consumer(void *arg)
{
    (void)arg;
    while (1) {
        pthread_mutex_lock(&g_logbuf.mutex);
        while (g_logbuf.count == 0 && !g_logbuf.shutdown)
            pthread_cond_wait(&g_logbuf.not_empty, &g_logbuf.mutex);

        if (g_logbuf.count == 0 && g_logbuf.shutdown) {
            pthread_mutex_unlock(&g_logbuf.mutex);
            break;
        }

        char tag[64];
        char data[LOG_BUF_SLOT_SZ];
        strncpy(tag,  g_logbuf.tags[g_logbuf.head],  sizeof(tag)  - 1);
        strncpy(data, g_logbuf.slots[g_logbuf.head], sizeof(data) - 1);
        tag[sizeof(tag)-1]   = '\0';
        data[sizeof(data)-1] = '\0';

        g_logbuf.head = (g_logbuf.head + 1) % LOG_BUF_SLOTS;
        g_logbuf.count--;
        pthread_cond_signal(&g_logbuf.not_full);
        pthread_mutex_unlock(&g_logbuf.mutex);

        /* Write to file */
        int fd = open(tag, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            write(fd, data, strlen(data));
            close(fd);
        }
    }
    return NULL;
}

/* Per-container pipe reader thread (producer) */
typedef struct { int pipe_fd; char log_path[256]; char name[64]; } reader_arg_t;

static void *pipe_reader(void *arg)
{
    reader_arg_t *ra = (reader_arg_t *)arg;
    char buf[LOG_BUF_SLOT_SZ];
    ssize_t n;

    while ((n = read(ra->pipe_fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        logbuf_push(ra->log_path, buf, (int)n);
    }
    close(ra->pipe_fd);
    free(ra);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Container slot helpers                                               */
/* ------------------------------------------------------------------ */
static container_t *find_container(const char *name)
{
    for (int i = 0; i < MAX_CONTAINERS; i++)
        if (g_containers[i].used &&
            strcmp(g_containers[i].name, name) == 0)
            return &g_containers[i];
    return NULL;
}

static container_t *alloc_container(void)
{
    for (int i = 0; i < MAX_CONTAINERS; i++)
        if (!g_containers[i].used)
            return &g_containers[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Kernel monitor helpers                                               */
/* ------------------------------------------------------------------ */
static void monitor_register(container_t *c)
{
    if (g_monitor_fd < 0) return;
    struct container_reg reg;
    memset(&reg, 0, sizeof(reg));
    reg.pid        = c->host_pid;
    reg.soft_limit = c->soft_mib * 1024 * 1024;
    reg.hard_limit = c->hard_mib * 1024 * 1024;
    strncpy(reg.name, c->name, sizeof(reg.name) - 1);
    if (ioctl(g_monitor_fd, MONITOR_REGISTER, &reg) < 0)
        supervisor_log("WARN: monitor register failed for %s: %s",
                       c->name, strerror(errno));
}

static void monitor_unregister(pid_t pid)
{
    if (g_monitor_fd < 0) return;
    struct container_unreg u;
    u.pid = pid;
    ioctl(g_monitor_fd, MONITOR_UNREGISTER, &u);
}

/* ------------------------------------------------------------------ */
/* Container launch                                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    char rootfs[512];
    char *argv[64];
    int  pipe_write;
} child_args_t;

/* Runs inside the new namespaces */
static int container_main(void *arg)
{
    child_args_t *ca = (child_args_t *)arg;

    /* Redirect stdout + stderr to pipe */
    dup2(ca->pipe_write, STDOUT_FILENO);
    dup2(ca->pipe_write, STDERR_FILENO);
    close(ca->pipe_write);

    /* Set hostname to first argv token */
    if (ca->argv[0])
        sethostname(ca->argv[0], strlen(ca->argv[0]));

    /* Mount /proc inside container */
    char proc_path[600];
    snprintf(proc_path, sizeof(proc_path), "%s/proc", ca->rootfs);
    mkdir(proc_path, 0555);
    mount("proc", proc_path, "proc",
          MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL);

    /* chroot */
    if (chroot(ca->rootfs) < 0) {
        perror("chroot");
        return 1;
    }
    chdir("/");

    execvp(ca->argv[0], ca->argv);
    perror("execvp");
    return 1;
}

static pid_t launch_container(const char *name, const char *rootfs,
                               char *cmd_argv[], int foreground,
                               long soft_mib, long hard_mib)
{
    pthread_mutex_lock(&g_containers_mutex);
    if (find_container(name)) {
        fprintf(stderr, "Container '%s' already exists\n", name);
        pthread_mutex_unlock(&g_containers_mutex);
        return -1;
    }
    container_t *c = alloc_container();
    if (!c) {
        fprintf(stderr, "Too many containers\n");
        pthread_mutex_unlock(&g_containers_mutex);
        return -1;
    }

    /* Build log path */
    mkdir(LOG_DIR, 0755);
    snprintf(c->log_path, sizeof(c->log_path), "%s/%s.log", LOG_DIR, name);

    /* Pipe for capturing stdout/stderr */
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0) {
        perror("pipe2");
        pthread_mutex_unlock(&g_containers_mutex);
        return -1;
    }

    /* Build child args */
    child_args_t *ca = calloc(1, sizeof(*ca));
    strncpy(ca->rootfs, rootfs, sizeof(ca->rootfs) - 1);
    ca->pipe_write = pipefd[1];
    for (int i = 0; cmd_argv[i] && i < 63; i++)
        ca->argv[i] = cmd_argv[i];

    /* Allocate clone stack */
    char *stack = malloc(STACK_SIZE);
    if (!stack) { free(ca); close(pipefd[0]); close(pipefd[1]);
                  pthread_mutex_unlock(&g_containers_mutex); return -1; }

    int flags = CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWNS | SIGCHLD;
    pid_t pid = clone(container_main, stack + STACK_SIZE, flags, ca);
    free(stack);
    close(pipefd[1]);   /* parent closes write end */

    if (pid < 0) {
        perror("clone");
        free(ca);
        close(pipefd[0]);
        pthread_mutex_unlock(&g_containers_mutex);
        return -1;
    }

    /* Fill container metadata */
    memset(c, 0, sizeof(*c));
    strncpy(c->name, name, sizeof(c->name) - 1);
    c->host_pid   = pid;
    c->start_time = time(NULL);
    c->state      = CS_RUNNING;
    c->soft_mib   = soft_mib;
    c->hard_mib   = hard_mib;
    snprintf(c->log_path, sizeof(c->log_path), "%s/%s.log", LOG_DIR, name);
    c->pipe_fd    = pipefd[0];
    c->used       = 1;
    pthread_mutex_unlock(&g_containers_mutex);

    /* Register with kernel monitor */
    monitor_register(c);

    /* Spawn pipe-reader thread (producer) */
    reader_arg_t *ra = malloc(sizeof(*ra));
    ra->pipe_fd = pipefd[0];
    strncpy(ra->log_path, c->log_path, sizeof(ra->log_path) - 1);
    strncpy(ra->name,     name,        sizeof(ra->name)     - 1);
    pthread_create(&c->log_thread, NULL, pipe_reader, ra);

    supervisor_log("started container '%s' pid=%d", name, pid);

    if (foreground) {
        int status;
        waitpid(pid, &status, 0);
        pthread_mutex_lock(&g_containers_mutex);
        c->state       = CS_STOPPED;
        c->exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        pthread_mutex_unlock(&g_containers_mutex);
        monitor_unregister(pid);
        supervisor_log("container '%s' exited (foreground)", name);
    }

    return pid;
}

/* ------------------------------------------------------------------ */
/* SIGCHLD handler — reap zombie children                              */
/* ------------------------------------------------------------------ */
static void sigchld_handler(int sig)
{
    (void)sig;
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        pthread_mutex_lock(&g_containers_mutex);
        for (int i = 0; i < MAX_CONTAINERS; i++) {
            if (g_containers[i].used && g_containers[i].host_pid == pid) {
                if (g_containers[i].state == CS_RUNNING)
                    g_containers[i].state = CS_STOPPED;
                g_containers[i].exit_status =
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                monitor_unregister(pid);
                supervisor_log("reaped container '%s' pid=%d",
                               g_containers[i].name, pid);
                break;
            }
        }
        pthread_mutex_unlock(&g_containers_mutex);
    }
}

static void sigterm_handler(int sig)
{
    (void)sig;
    supervisor_log("received signal %d, initiating shutdown", sig);
    g_running = 0;
}

/* ------------------------------------------------------------------ */
/* CLI command structs (sent over UNIX socket)                          */
/* ------------------------------------------------------------------ */
#define CMD_START  1
#define CMD_RUN    2
#define CMD_PS     3
#define CMD_LOGS   4
#define CMD_STOP   5

typedef struct {
    int  type;
    char name[64];
    char rootfs[512];
    char cmd[512];
    long soft_mib;
    long hard_mib;
} cli_request_t;

typedef struct {
    int  ok;
    char message[2048];
} cli_response_t;

/* ------------------------------------------------------------------ */
/* Supervisor: handle one CLI connection                                */
/* ------------------------------------------------------------------ */
static void handle_cli(int conn_fd)
{
    cli_request_t  req;
    cli_response_t resp;
    memset(&resp, 0, sizeof(resp));

    ssize_t n = recv(conn_fd, &req, sizeof(req), 0);
    if (n != sizeof(req)) {
        resp.ok = 0;
        snprintf(resp.message, sizeof(resp.message), "bad request");
        send(conn_fd, &resp, sizeof(resp), 0);
        return;
    }

    switch (req.type) {

    case CMD_START:
    case CMD_RUN: {
        /* Split req.cmd into argv */
        char buf[512];
        strncpy(buf, req.cmd, sizeof(buf) - 1);
        char *argv[64]; int argc = 0;
        char *tok = strtok(buf, " ");
        while (tok && argc < 63) { argv[argc++] = tok; tok = strtok(NULL, " "); }
        argv[argc] = NULL;

        int fg = (req.type == CMD_RUN);
        pid_t pid = launch_container(req.name, req.rootfs, argv,
                                     fg, req.soft_mib, req.hard_mib);
        if (pid < 0) {
            resp.ok = 0;
            snprintf(resp.message, sizeof(resp.message),
                     "failed to launch container '%s'", req.name);
        } else {
            resp.ok = 1;
            snprintf(resp.message, sizeof(resp.message),
                     "container '%s' started pid=%d", req.name, (int)pid);
        }
        break;
    }

    case CMD_PS: {
        resp.ok = 1;
        char *p = resp.message;
        int  rem = sizeof(resp.message) - 1;
        int  wrote = snprintf(p, rem,
            "%-16s %-8s %-20s %-16s %-10s %-10s\n",
            "NAME", "PID", "STARTED", "STATE", "SOFT(MiB)", "HARD(MiB)");
        p += wrote; rem -= wrote;
        pthread_mutex_lock(&g_containers_mutex);
        for (int i = 0; i < MAX_CONTAINERS && rem > 0; i++) {
            if (!g_containers[i].used) continue;
            container_t *c = &g_containers[i];
            char ts[32];
            struct tm *tm = localtime(&c->start_time);
            strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm);
            wrote = snprintf(p, rem,
                "%-16s %-8d %-20s %-16s %-10ld %-10ld\n",
                c->name, c->host_pid, ts,
                state_str(c->state), c->soft_mib, c->hard_mib);
            p += wrote; rem -= wrote;
        }
        pthread_mutex_unlock(&g_containers_mutex);
        break;
    }

    case CMD_LOGS: {
        pthread_mutex_lock(&g_containers_mutex);
        container_t *c = find_container(req.name);
        if (!c) {
            pthread_mutex_unlock(&g_containers_mutex);
            resp.ok = 0;
            snprintf(resp.message, sizeof(resp.message),
                     "no container named '%s'", req.name);
            break;
        }
        char log_path[256];
        strncpy(log_path, c->log_path, sizeof(log_path) - 1);
        pthread_mutex_unlock(&g_containers_mutex);

        int fd = open(log_path, O_RDONLY);
        if (fd < 0) {
            resp.ok = 0;
            snprintf(resp.message, sizeof(resp.message),
                     "log file not found: %s", log_path);
            break;
        }
        resp.ok = 1;
        ssize_t r = read(fd, resp.message, sizeof(resp.message) - 1);
        if (r < 0) r = 0;
        resp.message[r] = '\0';
        close(fd);
        break;
    }

    case CMD_STOP: {
        pthread_mutex_lock(&g_containers_mutex);
        container_t *c = find_container(req.name);
        if (!c) {
            pthread_mutex_unlock(&g_containers_mutex);
            resp.ok = 0;
            snprintf(resp.message, sizeof(resp.message),
                     "no container named '%s'", req.name);
            break;
        }
        pid_t pid = c->host_pid;
        c->state  = CS_KILLED;
        pthread_mutex_unlock(&g_containers_mutex);

        kill(pid, SIGTERM);
        usleep(200000);
        kill(pid, SIGKILL);
        monitor_unregister(pid);

        resp.ok = 1;
        snprintf(resp.message, sizeof(resp.message),
                 "stopped container '%s'", req.name);
        break;
    }

    default:
        resp.ok = 0;
        snprintf(resp.message, sizeof(resp.message), "unknown command");
    }

    send(conn_fd, &resp, sizeof(resp), 0);
}

/* ------------------------------------------------------------------ */
/* Supervisor main loop                                                 */
/* ------------------------------------------------------------------ */
static int run_supervisor(const char *rootfs_base)
{
    (void)rootfs_base;

    /* Signal handlers */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sa.sa_flags   = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_handler = sigterm_handler;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    /* Init bounded log buffer */
    logbuf_init();
    pthread_t consumer_tid;
    pthread_create(&consumer_tid, NULL, log_consumer, NULL);

    /* Try to open kernel monitor device */
    g_monitor_fd = open(MONITOR_DEVICE, O_RDWR);
    if (g_monitor_fd < 0)
        supervisor_log("WARN: cannot open %s (%s) — memory limits disabled",
                       MONITOR_DEVICE, strerror(errno));
    else
        supervisor_log("kernel monitor device opened");

    /* UNIX domain socket for CLI */
    unlink(SOCKET_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    listen(srv, 8);
    chmod(SOCKET_PATH, 0666);

    supervisor_log("supervisor ready, listening on %s", SOCKET_PATH);

    /* Make socket non-blocking so we can check g_running */
    fcntl(srv, F_SETFL, O_NONBLOCK);

    while (g_running) {
        int conn = accept(srv, NULL, NULL);
        if (conn < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(50000);
                continue;
            }
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        handle_cli(conn);
        close(conn);
    }

    supervisor_log("shutting down — stopping all containers");

    /* Send SIGTERM to all running containers */
    pthread_mutex_lock(&g_containers_mutex);
    for (int i = 0; i < MAX_CONTAINERS; i++) {
        if (g_containers[i].used &&
            g_containers[i].state == CS_RUNNING) {
            kill(g_containers[i].host_pid, SIGTERM);
        }
    }
    pthread_mutex_unlock(&g_containers_mutex);

    sleep(1);   /* allow containers to exit */

    /* Drain remaining children */
    while (waitpid(-1, NULL, WNOHANG) > 0) {}

    /* Shutdown log consumer */
    pthread_mutex_lock(&g_logbuf.mutex);
    g_logbuf.shutdown = 1;
    pthread_cond_signal(&g_logbuf.not_empty);
    pthread_mutex_unlock(&g_logbuf.mutex);
    pthread_join(consumer_tid, NULL);

    /* Join per-container log threads */
    pthread_mutex_lock(&g_containers_mutex);
    for (int i = 0; i < MAX_CONTAINERS; i++) {
        if (g_containers[i].used && g_containers[i].log_thread)
            pthread_join(g_containers[i].log_thread, NULL);
    }
    pthread_mutex_unlock(&g_containers_mutex);

    if (g_monitor_fd >= 0) close(g_monitor_fd);
    close(srv);
    unlink(SOCKET_PATH);

    supervisor_log("supervisor exited cleanly");
    return 0;
}

/* ------------------------------------------------------------------ */
/* CLI client: send request, print response                             */
/* ------------------------------------------------------------------ */
static int cli_send(cli_request_t *req)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "Cannot connect to supervisor at %s\n"
                        "Is the supervisor running?\n", SOCKET_PATH);
        close(fd);
        return 1;
    }

    send(fd, req, sizeof(*req), 0);

    cli_response_t resp;
    ssize_t n = recv(fd, &resp, sizeof(resp), 0);
    close(fd);

    if (n != sizeof(resp)) {
        fprintf(stderr, "short response from supervisor\n");
        return 1;
    }

    printf("%s\n", resp.message);
    return resp.ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr,
            "Usage:\n"
            "  %s supervisor <rootfs-base>\n"
            "  %s start  <name> <rootfs> <cmd> [args] [--soft-mib N] [--hard-mib N]\n"
            "  %s run    <name> <rootfs> <cmd> [args]\n"
            "  %s ps\n"
            "  %s logs   <name>\n"
            "  %s stop   <name>\n",
            argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
        return 1;
    }

    const char *subcmd = argv[1];

    /* ---- supervisor mode ---- */
    if (strcmp(subcmd, "supervisor") == 0) {
        if (argc < 3) { fprintf(stderr, "supervisor requires rootfs-base\n"); return 1; }
        return run_supervisor(argv[2]);
    }

    /* ---- ps ---- */
    if (strcmp(subcmd, "ps") == 0) {
        cli_request_t req = {0};
        req.type = CMD_PS;
        return cli_send(&req);
    }

    /* ---- logs ---- */
    if (strcmp(subcmd, "logs") == 0) {
        if (argc < 3) { fprintf(stderr, "logs requires container name\n"); return 1; }
        cli_request_t req = {0};
        req.type = CMD_LOGS;
        strncpy(req.name, argv[2], sizeof(req.name) - 1);
        return cli_send(&req);
    }

    /* ---- stop ---- */
    if (strcmp(subcmd, "stop") == 0) {
        if (argc < 3) { fprintf(stderr, "stop requires container name\n"); return 1; }
        cli_request_t req = {0};
        req.type = CMD_STOP;
        strncpy(req.name, argv[2], sizeof(req.name) - 1);
        return cli_send(&req);
    }

    /* ---- start / run ---- */
    if (strcmp(subcmd, "start") == 0 || strcmp(subcmd, "run") == 0) {
        if (argc < 5) {
            fprintf(stderr, "%s requires: <name> <rootfs> <cmd> [args]\n", subcmd);
            return 1;
        }

        cli_request_t req;
        memset(&req, 0, sizeof(req));
        req.type = (strcmp(subcmd, "run") == 0) ? CMD_RUN : CMD_START;
        strncpy(req.name,   argv[2], sizeof(req.name)   - 1);
        strncpy(req.rootfs, argv[3], sizeof(req.rootfs) - 1);

        /* Build cmd string from remaining args, watch for --soft-mib / --hard-mib */
        char cmdbuf[512] = "";
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--soft-mib") == 0 && i + 1 < argc) {
                req.soft_mib = atol(argv[++i]);
            } else if (strcmp(argv[i], "--hard-mib") == 0 && i + 1 < argc) {
                req.hard_mib = atol(argv[++i]);
            } else {
                if (cmdbuf[0]) strncat(cmdbuf, " ", sizeof(cmdbuf) - strlen(cmdbuf) - 1);
                strncat(cmdbuf, argv[i], sizeof(cmdbuf) - strlen(cmdbuf) - 1);
            }
        }
        strncpy(req.cmd, cmdbuf, sizeof(req.cmd) - 1);
        return cli_send(&req);
    }

    fprintf(stderr, "Unknown subcommand: %s\n", subcmd);
    return 1;
}
