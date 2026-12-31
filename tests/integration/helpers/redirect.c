// SPDX-License-Identifier: GPL-3.0-or-later
/* Preloaded into lcsd. LCS_FAKE_SYSLOG is a socket used instead of /dev/log.
 * Names "*.test" resolve to 127.0.0.1, but not while LCS_DNS_DOWN exists. A
 * query while LCS_DNS_SLOW exists waits for its end, and gets 127.0.0.9.
 * With LCS_TEST_ADDRESSES they have these addresses, separated by spaces.
 * The host name is the content of the file LCS_TEST_HOSTNAME, if set.
 * TCP buffers have LCS_TEST_BUFFERS bytes, if set.
 * A process group is killed LCS_TEST_SLOW_KILL milliseconds later, if set, like
 * one which waits for storage.
 * LCS_TEST_SUSPENDED is a file with the seconds for which the system was
 * suspended, when the monotonic clock stands still.
 * Connections of a process come from the address LCS_TEST_SOURCE, if set. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void shrink(int fd)
{
    const char *bytes = getenv("LCS_TEST_BUFFERS");
    if (!bytes) return;
    int size = atoi(bytes);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
}

int listen(int fd, int backlog)
{
    static int (*real)(int, int);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "listen");
    shrink(fd); /* Accepted connections inherit it. */
    return real(fd, backlog);
}

int connect(int fd, const struct sockaddr *address, socklen_t length)
{
    static int (*real)(int, const struct sockaddr *, socklen_t);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "connect");
    const char *target = getenv("LCS_FAKE_SYSLOG");
    struct sockaddr_un other = {.sun_family = AF_UNIX};
    if (target && strlen(target) < sizeof(other.sun_path) && address->sa_family == AF_UNIX &&
        !strcmp(((const struct sockaddr_un *)address)->sun_path, "/dev/log"))
    {
        strcpy(other.sun_path, target);
        return real(fd, (const struct sockaddr *)&other, sizeof(other));
    }
    if (address->sa_family == AF_INET) shrink(fd);
    const char *source = getenv("LCS_TEST_SOURCE");
    struct sockaddr_in own = {.sin_family = AF_INET};
    if (source && address->sa_family == AF_INET && inet_pton(AF_INET, source, &own.sin_addr) == 1)
        (void)bind(fd, (const struct sockaddr *)&own, sizeof(own));
    return real(fd, address, length);
}

int kill(pid_t pid, int number)
{
    static int (*real)(pid_t, int);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "kill");
    const char *delay = getenv("LCS_TEST_SLOW_KILL");
    if (!delay || pid >= -1 || number != SIGKILL) return real(pid, number);
    pid_t helper = fork();
    if (!helper)
    {
        if (fork()) _exit(0); /* Nobody has to wait for the second one. */
        usleep((useconds_t)atoi(delay) * 1000u);
        real(pid, number);
        _exit(0);
    }
    (void)waitpid(helper, NULL, 0);
    return 0;
}

int clock_gettime(clockid_t id, struct timespec *now)
{
    static int (*real)(clockid_t, struct timespec *);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "clock_gettime");
    int result = real(id, now);
    const char *path = getenv("LCS_TEST_SUSPENDED");
    FILE *file = !result && path && id == CLOCK_MONOTONIC ? fopen(path, "r") : NULL;
    if (!file) return result;
    long seconds = 0;
    if (fscanf(file, "%ld", &seconds) == 1) now->tv_sec -= seconds;
    (void)fclose(file);
    return result;
}

int gethostname(char *name, size_t size)
{
    static int (*real)(char *, size_t);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "gethostname");
    const char *path = getenv("LCS_TEST_HOSTNAME");
    FILE *file = path ? fopen(path, "r") : NULL;
    if (!file) return real(name, size);
    if (!fgets(name, (int)size, file)) *name = 0;
    name[strcspn(name, "\n")] = 0;
    return fclose(file);
}

int getaddrinfo(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **result)
{
    static int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "getaddrinfo");
    const char *down = getenv("LCS_DNS_DOWN"), *slow = getenv("LCS_DNS_SLOW");
    size_t length = name ? strlen(name) : 0;
    if (length > 5 && !strcmp(name + length - 5, ".test") && slow && !access(slow, F_OK))
    {
        while (!access(slow, F_OK)) usleep(10000);
        return real("127.0.0.9", service, hints, result);
    }
    const char *addresses = getenv("LCS_TEST_ADDRESSES");
    if (length > 5 && !strcmp(name + length - 5, ".test") && addresses)
    {
        char list[256]; char *rest = NULL;
        struct addrinfo **end = result;
        snprintf(list, sizeof(list), "%s", addresses);
        for (char *one = strtok_r(list, " ", &rest); one; one = strtok_r(NULL, " ", &rest))
        {
            int failed = real(one, service, hints, end);
            if (failed) return failed;
            while (*end) end = &(*end)->ai_next;
        }
        return 0;
    }
    if (length > 5 && !strcmp(name + length - 5, ".test"))
        return down && !access(down, F_OK) ? EAI_AGAIN : real("127.0.0.1", service, hints, result);
    return real(name, service, hints, result);
}
