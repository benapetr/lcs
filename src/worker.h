// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_WORKER_H
#define LCS_WORKER_H
#include "log.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* Backend workers do not exec themselves, so their parent-death handler can
 * terminate the entire process group, including any external helper commands. */
static inline void lcs_worker_parent_lost(int signal_number)
{
    (void)signal_number;
    (void)kill(-getpid(), SIGKILL);
    _exit(125);
}

/* Child only, before any backend action. Close the fork/prctl race and avoid
 * letting inherited daemon signal masks suppress parent-death cancellation. */
static inline void lcs_worker_bind_parent(pid_t parent)
{
    struct sigaction action = {0};
    action.sa_handler = lcs_worker_parent_lost;
    sigemptyset(&action.sa_mask);
    sigset_t mask;
    sigemptyset(&mask); sigaddset(&mask, SIGTERM);
    if (setpgid(0, 0) || sigaction(SIGTERM, &action, NULL) ||
        sigprocmask(SIG_UNBLOCK, &mask, NULL) || prctl(PR_SET_PDEATHSIG, SIGTERM))
        _exit(125);
    if (getppid() != parent)
        lcs_worker_parent_lost(SIGTERM);
}

/* As fork(). The child keeps none of the listeners, connections and files of the
 * daemon, and is the leader of a process group which cancel() can kill. */
static inline pid_t lcs_worker_fork(void)
{
    pid_t parent = getpid(), child = fork();
    if (!child)
    {
        lcs_worker_bind_parent(parent);
        (void)close_range(3, ~0u, 0);
        lcs_log_forget_descriptors();
    }
    else if (child > 0)
        (void)setpgid(child, child); /* It may be cancelled before it runs. */
    return child;
}

/* Returns 0 while it runs, 1 with its exit code (-1 if a signal ended it), and
 * -1 when waitpid fails. */
static inline int lcs_worker_collect(pid_t pid, int *code)
{
    int status = 0;
    pid_t got;
    do { got = waitpid(pid, &status, WNOHANG); } while (got < 0 && errno == EINTR);
    if (got <= 0)
        return got < 0 ? -1 : 0;
    *code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return 1;
}

static inline void lcs_worker_cancel(pid_t pid)
{
    if (pid > 0 && kill(-pid, SIGKILL))
        (void)kill(pid, SIGKILL);
}

/* Tests make a worker slow with an environment variable. */
static inline void lcs_worker_test_delay(const char *name)
{
    const char *value = getenv(name);
    if (!value || !*value)
        return;
    char *end;
    unsigned long delay_ms = strtoul(value, &end, 10);
    if (!*end && delay_ms <= 60000)
        usleep((useconds_t)(delay_ms * 1000));
}

/* Exec resets caught signals. Keep the process-group supervisor alive while
 * the foreground hook and its commands run; cancellation kills the whole group.
 * Hooks must be idempotent foreground commands, not daemon launchers. */
static inline _Noreturn void lcs_worker_exec_hook(const char *path)
{
    pid_t supervisor = getpid(), command = fork();
    if (command < 0) _exit(127);
    if (!command)
    {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != supervisor)
            _exit(125);
        /* The daemon ignores it, which exec would pass on. */
        (void)signal(SIGPIPE, SIG_DFL);
        execl(path, path, (char *)NULL);
        _exit(127);
    }
    int status;
    pid_t got;
    do { got = waitpid(command, &status, 0); } while (got < 0 && errno == EINTR);
    _exit(got > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}
#endif
