// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "log.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define LINE_MAX_BYTES 2048

static bool g_foreground;
static bool g_syslog_enabled;
static bool g_timestamp_enabled;
static int g_verbosity;
static char g_ident[32];
static int g_syslog_fd = -1;
static unsigned long g_lost;

static void connect_syslog(void)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "/dev/log"};
    if (g_syslog_fd >= 0)
        close(g_syslog_fd);
    g_syslog_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_syslog_fd >= 0 && connect(g_syslog_fd, (struct sockaddr *)&address, sizeof(address)) != 0)
    {
        close(g_syslog_fd);
        g_syslog_fd = -1;
    }
}

void lcs_log_open(const char *ident, bool foreground, int verbosity, bool syslog_enabled, bool timestamp_enabled)
{
    g_foreground = foreground;
    g_syslog_enabled = syslog_enabled;
    g_timestamp_enabled = timestamp_enabled;
    g_verbosity = verbosity;
    snprintf(g_ident, sizeof(g_ident), "%s", ident);
    if (g_syslog_enabled)
        connect_syslog();
}

void lcs_log_close(void)
{
    if (g_syslog_fd >= 0)
        close(g_syslog_fd);
    g_syslog_fd = -1;
}

void lcs_log_forget_descriptors(void)
{
    g_syslog_fd = -1;
}

/* A log service waiting for a dead disk stops reading. The daemon renews leases
 * in the same thread, so it must rather lose messages than wait. libc's syslog()
 * and stdio would wait. */
static bool send_syslog(int priority, const char *text)
{
    char line[LINE_MAX_BYTES + 128], when[32] = "";
    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now))
        strftime(when, sizeof(when), "%b %e %H:%M:%S", &tm_now);
    int length = snprintf(line, sizeof(line), "<%d>%s %s[%ld]: %s", LOG_DAEMON | priority, when, g_ident, (long)getpid(), text);
    if (length >= (int)sizeof(line))
        length = (int)sizeof(line) - 1;
    for (int attempt = 0; attempt < 2; attempt++)
    {
        if (g_syslog_fd >= 0 && send(g_syslog_fd, line, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
            return true;
        if (g_syslog_fd >= 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS))
            return false;
        connect_syslog(); /* The log service was restarted. */
    }
    return false;
}

static bool send_stderr(const char *label, const char *text)
{
    char line[LINE_MAX_BYTES + 64], when[16] = "";
    if (g_timestamp_enabled)
    {
        time_t now = time(NULL);
        struct tm tm_now;
        if (!localtime_r(&now, &tm_now) || !strftime(when, sizeof(when), "%H:%M:%S: ", &tm_now))
            snprintf(when, sizeof(when), "00:00:00: ");
    }
    int length = snprintf(line, sizeof(line), "%s%s: %s\n", when, label, text);
    if (length >= (int)sizeof(line))
    {
        length = (int)sizeof(line) - 1;
        line[length - 1] = '\n';
    }
    ssize_t sent = send(STDERR_FILENO, line, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent < 0 && errno == ENOTSOCK)
    {
        /* A pipe reported as writable takes PIPE_BUF bytes at once. The flags of
         * an inherited terminal or pipe belong to others too, so keep them. */
        struct pollfd ready = {.fd = STDERR_FILENO, .events = POLLOUT};
        if (poll(&ready, 1, 0) == 1 && (ready.revents & POLLOUT))
            sent = write(STDERR_FILENO, line, (size_t)length);
    }
    return sent == length;
}

static void deliver(int priority, const char *label, const char *text, bool *lost)
{
    if (g_syslog_enabled && !send_syslog(priority, text))
        *lost = true;
    if (g_foreground && !send_stderr(label, text))
        *lost = true;
}

/* Texts may come from other hosts. Neither line ends nor other control
 * characters, which UTF-8 has as well, or invalid bytes get into the log. */
static void escape_text(char *line, size_t size, const char *text)
{
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; )
    {
        size_t length = lcs_utf8_length(p);
        bool control = *p < 0x20 || *p == 0x7f || (*p == 0xc2 && length && p[1] < 0xa0);
        if (used + 9 > size)
            break;
        for (size_t end = length ? length : 1; end > 0; end--, p++)
        {
            if (length && !control)
                line[used++] = (char)*p;
            else
                used += (size_t)snprintf(line + used, 5, "\\x%02x", *p);
        }
    }
    line[used] = '\0';
}

static void log_v(int priority, const char *label, const char *fmt, va_list ap)
{
    char raw[LINE_MAX_BYTES], text[LINE_MAX_BYTES];
    int saved_errno = errno;
    bool lost = false;
    vsnprintf(raw, sizeof(raw), fmt, ap);
    escape_text(text, sizeof(text), raw);
    deliver(priority, label, text, &lost);
    if (lost)
        g_lost++;
    else if (g_lost)
    {
        unsigned long count = g_lost;
        g_lost = 0;
        snprintf(text, sizeof(text), "%lu log messages were lost because the log did not accept them", count);
        deliver(LOG_WARNING, "warn", text, &lost);
    }
    errno = saved_errno;
}

void lcs_log_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_INFO, "info", fmt, ap);
    va_end(ap);
}

void lcs_log_warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_WARNING, "warn", fmt, ap);
    va_end(ap);
}

void lcs_log_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_ERR, "error", fmt, ap);
    va_end(ap);
}

void lcs_log_debug(const char *fmt, ...)
{
    if (g_verbosity < 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_DEBUG, "debug", fmt, ap);
    va_end(ap);
}

void lcs_log_debug2(const char *fmt, ...)
{
    if (g_verbosity < 2)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_DEBUG, "debug2", fmt, ap);
    va_end(ap);
}

void lcs_log_debug3(const char *fmt, ...)
{
    if (g_verbosity < 3)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_DEBUG, "debug3", fmt, ap);
    va_end(ap);
}

void lcs_log_debug4(const char *fmt, ...)
{
    if (g_verbosity < 4)
        return;
    va_list ap;
    va_start(ap, fmt);
    log_v(LOG_DEBUG, "debug4", fmt, ap);
    va_end(ap);
}
