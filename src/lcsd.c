// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "cluster.h"
#include "config_reload.h"
#include "config_peer.h"
#include "config_manager.h"
#include "cluster_record.h"
#include "membership.h"
#include "waiting.h"
#include "config.h"
#include "daemon_state.h"
#include "epoll_util.h"
#include "group.h"
#include "lease.h"
#include "cli_server.h"
#include "log.h"
#include "metrics.h"
#include "peer.h"
#include "resources.h"
#include "scheduler.h"
#include "util.h"
#include "vip.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_reload;
daemon_state_t g_state;
int g_cli_server_fd = -1;
int g_tcp_fd = -1;
int g_metrics_fd = -1;

typedef struct
{
    const char *config_path;
    bool daemonize;
    bool no_syslog;
    bool no_timestamp;
    int verbosity;
    bool exit_now;
    int exit_code;
    const char *program;
} daemon_options_t;

static void close_listener_fds(void)
{
    if (g_cli_server_fd >= 0)
    {
        close(g_cli_server_fd);
        g_cli_server_fd = -1;
    }
    if (g_tcp_fd >= 0)
    {
        close(g_tcp_fd);
        g_tcp_fd = -1;
    }
    if (g_metrics_fd >= 0)
    {
        close(g_metrics_fd);
        g_metrics_fd = -1;
    }
}

static void on_signal(int signo)
{
    if (signo == SIGHUP)
    {
        g_reload = 1;
        return;
    }

    if (signo == SIGTERM || signo == SIGINT)
        g_stop = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGTERM, &sa, NULL) != 0 ||
        sigaction(SIGHUP, &sa, NULL) != 0)
        return -1;

    signal(SIGPIPE, SIG_IGN);
    return 0;
}

static void usage(FILE *out)
{
    fprintf(out, "usage: lcsd [--version]\n");
    fprintf(out, "       lcsd -c CONFIG [--daemonize] [--no-syslog] [--no-timestamp] [-v|--verbose] [-vv] [-vvv] [-vvvv]\n");
}

static int daemonize_process(void)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;

    if (pid > 0)
        _exit(0);

    if (setsid() < 0)
        return -1;

    signal(SIGHUP, SIG_IGN);
    pid = fork();
    if (pid < 0)
        return -1;

    if (pid > 0)
        _exit(0);

    umask(027);
    if (chdir("/") != 0)
        return -1;

    int fd = open("/dev/null", O_RDWR);
    if (fd < 0)
        return -1;

    dup2(fd, STDIN_FILENO);
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO)
        close(fd);

    return 0;
}

static int write_pidfile(const char *path)
{
    if (!path || !*path)
        return 0;

    if (lcs_mkdir_parent(path, 0755) != 0)
        return -1;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;

    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
    int rc = (len > 0 && write(fd, buf, (size_t)len) == len) ? 0 : -1;
    close(fd);
    return rc;
}

static int create_unix_listener(const char *path)
{
    if (lcs_mkdir_parent(path, 0755) != 0)
        return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
    {
        errno = ENAMETOOLONG;
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

/* All addresses: IPv6, which includes IPv4 as mapped addresses. */
static int create_any_listener(uint16_t port)
{
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1, no = 0;
    struct sockaddr_in6 address = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)) == 0 &&
        bind(fd, (const struct sockaddr *)&address, sizeof(address)) == 0 && listen(fd, 16) == 0)
        return fd;
    close(fd);
    return -1;
}

static int create_tcp_listener(const char *bind_address, uint16_t port)
{
    if (!*bind_address)
    {
        int any = create_any_listener(port);
        if (any >= 0)
            return any;
        /* Without IPv6, all IPv4 addresses. */
    }
    char port_buf[16];
    snprintf(port_buf, sizeof(port_buf), "%u", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(*bind_address ? bind_address : NULL, port_buf, &hints, &res);
    if (gai != 0)
    {
        errno = EINVAL;
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
    {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0)
            continue;

        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 16) == 0)
            break;

        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int lcs_init_metrics_socket(void)
{
    if (g_state.cfg.metrics_enabled)
    {
        g_metrics_fd = create_tcp_listener(g_state.cfg.metrics_bind_address, g_state.cfg.metrics_port);
        if (g_metrics_fd < 0)
        {
            lcs_log_error("failed to listen on metrics HTTP %s:%u: %s", g_state.cfg.metrics_bind_address, g_state.cfg.metrics_port, strerror(errno));
            close_listener_fds();
            unlink(g_state.cfg.socket_path);
            return 1;
        }
        if (lcs_set_fd_nonblocking(g_metrics_fd) != 0)
        {
            lcs_log_error("failed to set metrics listener nonblocking: %s", strerror(errno));
            close_listener_fds();
            unlink(g_state.cfg.socket_path);
            return 1;
        }
    }
    return 0;
}

static int lcs_init_open_sockets(void)
{
    g_cli_server_fd = create_unix_listener(g_state.cfg.socket_path);
    if (g_cli_server_fd < 0)
    {
        lcs_log_error("failed to listen on %s: %s", g_state.cfg.socket_path, strerror(errno));
        return 1;
    }
    if (lcs_set_fd_nonblocking(g_cli_server_fd) != 0)
    {
        lcs_log_error("failed to set local listener nonblocking: %s", strerror(errno));
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return 1;
    }
    g_tcp_fd = create_tcp_listener(g_state.cfg.bind_address, g_state.cfg.port);
    if (g_tcp_fd < 0)
    {
        lcs_log_error("failed to listen on TCP %s:%u: %s", *g_state.cfg.bind_address ? g_state.cfg.bind_address : "*", g_state.cfg.port, strerror(errno));
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return 1;
    }
    if (lcs_set_fd_nonblocking(g_tcp_fd) != 0)
    {
        lcs_log_error("failed to set TCP listener nonblocking: %s", strerror(errno));
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return 1;
    }
    return 0;
}

static void daemon_options_init(daemon_options_t *opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->config_path = LCS_DEFAULT_CONFIG_PATH;
}

static void parse_daemon_args(int argc, char **argv, daemon_options_t *opts)
{
    static const struct option long_opts[] = {
        { "config",       required_argument, NULL, 'c' },
        { "daemonize",    no_argument,       NULL, 'd' },
        { "no-syslog",    no_argument,       NULL, 'S' },
        { "no-timestamp", no_argument,       NULL, 'T' },
        { "verbose",      no_argument,       NULL, 'v' },
        { "version",      no_argument,       NULL, 'V' },
        { "help",         no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "c:dvhV", long_opts, NULL)) != -1)
    {
        switch (opt)
        {
            case 'c':
                opts->config_path = optarg;
                break;
            case 'd':
                opts->daemonize = true;
                break;
            case 'S':
                opts->no_syslog = true;
                break;
            case 'T':
                opts->no_timestamp = true;
                break;
            case 'v':
                opts->verbosity++;
                break;
            case 'V':
                printf("lcsd %s build_flags=WITH_SYSTEMD=%s\n", LCS_VERSION, LCS_WITH_SYSTEMD_VALUE);
                opts->exit_now = true;
                opts->exit_code = 0;
                return;
            case 'h':
                usage(stdout);
                opts->exit_now = true;
                opts->exit_code = 0;
                return;
            default:
                usage(stderr);
                opts->exit_now = true;
                opts->exit_code = 2;
                return;
        }
    }
}

static int load_daemon_config(const daemon_options_t *opts)
{
    memset(&g_state, 0, sizeof(g_state));
    char err[256] = {0};
    lcs_config_state_t state = lcs_config_bootstrap_inspect(opts->config_path);
    int result = state == LCS_CONFIG_STATE_NONE ? 1 :
        lcs_config_load_cluster(opts->config_path, &g_state.cfg, err, sizeof(err));
    if (result > 0 || (!result && state == LCS_CONFIG_STATE_CREATED && g_state.cfg.node_count))
        result = lcs_config_load(opts->config_path, &g_state.cfg, err, sizeof(err));
    if (result != 0)
    {
        lcs_log_open("lcsd", !opts->daemonize, opts->verbosity, !opts->no_syslog, !opts->no_timestamp);
        lcs_log_error("config error: %s", err);
        lcs_log_close();
        return -1;
    }
    return 0;
}

static int enter_runtime_mode(const daemon_options_t *opts)
{
    if (opts->daemonize && daemonize_process() != 0)
    {
        fprintf(stderr, "lcsd: failed to daemonize: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static bool open_daemon_log(const daemon_options_t *opts)
{
    bool syslog_enabled = g_state.cfg.syslog_enabled && !opts->no_syslog;
    lcs_log_open("lcsd", !opts->daemonize, opts->verbosity, syslog_enabled,
                 !opts->no_timestamp);
    return syslog_enabled;
}

static bool g_first_start;

/* Called in a storage worker. */
static void report_storage(const char *name, const char *problem)
{
    if (problem)
        lcs_log_error("cannot save %s: %s; configuration changes wait until storage works, running resources are not affected",
                      name, problem);
    else
        lcs_log_info("configuration storage works again; saved %s", name);
}

static void initialize_daemon_state(void)
{
    lcs_config_agreement_worker_persistent = true;
    lcs_config_store_report = report_storage;
    g_state.config_initialization_auto_resume = true;
    g_state.config_activation_auto_resume = true;
    lcs_vip_set_backend(g_state.cfg.vip_backend);
    g_state.self_index = lcs_config_self_index(&g_state.cfg);
    g_state.instance_id = lcs_random_u64();
    g_state.voting_ready = false;
    g_state.voting_not_before_ms = lcs_now_ms();
    /* The host of a new cluster, or one which has not finished joining, never
     * granted a lease before. */
    if (!g_first_start && g_state.cfg.nodes[g_state.self_index].role != LCS_NODE_JOINING)
        g_state.voting_not_before_ms += lcs_config_runtime_recovery_ms(&g_state.config_runtime, &g_state.cfg);
    g_state.quorum_needed = lcs_config_quorum(&g_state.cfg);
    g_state.votes_seen = 0;
    g_state.started_ms = lcs_now_ms();
    g_state.effective_protocol_version = LCS_PEER_PROTO_MIN_VERSION;

    for (size_t i = 0; i < LCS_MAX_NODES; i++)
        g_state.peers[i].fd = -1;

    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        g_state.resources[i].owner_node = -1;
        g_state.resources[i].owner_instance_id = 0;
        g_state.resources[i].state = LCS_RES_STOPPED;
        g_state.lease_grants[i].owner_node = -1;
    }
}

static void log_startup_config(const daemon_options_t *opts, bool syslog_enabled)
{
    lcs_log_info("startup config: config=%s daemonize=%s syslog=%s stdout_timestamp=%s vip_backend=%s build_flags=WITH_SYSTEMD=%s verbosity=%d node=%s self_index=%d cluster=%s",
                 opts->config_path,
                 opts->daemonize ? "true" : "false",
                 syslog_enabled ? "true" : "false",
                 opts->no_timestamp ? "false" : "true",
                 g_state.cfg.vip_backend == LCS_VIP_BACKEND_NETLINK ? "netlink" : "ip",
                 LCS_WITH_SYSTEMD_VALUE,
                 opts->verbosity,
                 g_state.cfg.self_name,
                 g_state.self_index,
                 *g_state.cfg.cluster_name ? g_state.cfg.cluster_name : "-");
    lcs_log_info("startup config: bind=%s port=%u socket=%s pidfile=%s metrics=%s metrics_bind=%s metrics_port=%u nodes=%zu vips=%zu quorum_needed=%u",
                 *g_state.cfg.bind_address ? g_state.cfg.bind_address : "*",
                 g_state.cfg.port,
                 g_state.cfg.socket_path,
                 *g_state.cfg.pidfile_path ? g_state.cfg.pidfile_path : "-",
                 g_state.cfg.metrics_enabled ? "true" : "false",
                 g_state.cfg.metrics_enabled ? g_state.cfg.metrics_bind_address : "-",
                 g_state.cfg.metrics_port,
                 lcs_config_host_count(&g_state.cfg),
                 g_state.cfg.resource_count,
                 g_state.quorum_needed);
    lcs_log_info("startup config: allow_from=%s source_filter=%s peers_only=%s",
                 g_state.cfg.allow_from,
                 g_state.cfg.source_allowlist.disabled ? "disabled" : "enabled",
                 g_state.cfg.peers_only ? "true" : "false");
    lcs_log_info("startup config: lease_ms=%u renew_ms=%u peer_timeout_ms=%u probe_count=%u probe_timeout_ms=%u hook_timeout_ms=%u secret_configured=%s",
                 g_state.cfg.lease_ms,
                 g_state.cfg.renew_ms,
                 g_state.cfg.peer_timeout_ms,
                 g_state.cfg.probe_count,
                 g_state.cfg.probe_timeout_ms,
                 g_state.cfg.hook_timeout_ms,
                 *g_state.cfg.secret ? "true" : "false");
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        if (resource->interface_normalized)
        {
            lcs_log_warn("VIP %s interface %s normalized to %s; use the kernel interface name without @parent in config", resource->name, resource->interface_original, resource->interface);
        }
    }
}

static int setup_runtime(int *epoll_fd)
{
    if (install_signal_handlers() != 0)
    {
        lcs_log_error("failed to install signal handlers: %s", strerror(errno));
        return -1;
    }

    bool manages_vips = false;
    if (lcs_config_member_role(&g_state.cfg.nodes[g_state.self_index]) == LCS_NODE_FULL)
    {
        for (size_t i = 0; i < g_state.cfg.resource_count; i++)
        {
            if (g_state.cfg.resources[i].type == LCS_RESOURCE_VIP)
            {
                manages_vips = true;
                break;
            }
        }
    }
    char historical_error[256];
    int historical_vips = config_manager_has_historical_vips(historical_error, sizeof(historical_error));
    if (historical_vips < 0) { lcs_log_error("cannot inspect recovery capabilities: %s", historical_error); return -1; }
    manages_vips = manages_vips || historical_vips > 0;
    if (manages_vips && !lcs_vip_dry_run_enabled())
    {
        char capability_error[512];
        if (lcs_vip_check_capabilities(capability_error,
                                       sizeof(capability_error)) != 0)
        {
            lcs_log_error("VIP capability check failed: %s", capability_error);
            return -1;
        }
    }

    if (!config_manager_recovering()) resources_begin_startup_cleanup();
    peer_resolve_configured_addresses();

    if (lcs_init_open_sockets() != 0)
        return -1;


    if (lcs_init_metrics_socket() != 0)
        return -1;

    *epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (*epoll_fd < 0)
    {
        lcs_log_error("failed to create epoll instance: %s", strerror(errno));
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return -1;
    }
    if (lcs_add_epoll_fd(*epoll_fd, g_cli_server_fd, LCS_EPOLL_CLI_SERVER_LISTENER) != 0 ||
        lcs_add_epoll_fd(*epoll_fd, g_tcp_fd, LCS_EPOLL_PEER) != 0 ||
        (g_metrics_fd >= 0 && lcs_add_epoll_fd(*epoll_fd, g_metrics_fd, LCS_EPOLL_METRICS) != 0))
    {
        lcs_log_error("failed to register listener with epoll: %s", strerror(errno));
        close(*epoll_fd);
        *epoll_fd = -1;
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return -1;
    }
    if (write_pidfile(g_state.cfg.pidfile_path) != 0)
    {
        lcs_log_error("failed to write pidfile %s: %s", g_state.cfg.pidfile_path, strerror(errno));
        close(*epoll_fd);
        *epoll_fd = -1;
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        return -1;
    }
    return 0;
}

static void log_daemon_started(void)
{
    lcs_log_info("lcsd started node=%s instance=%llu socket=%s tcp=%s:%u metrics=%s:%u quorum=%u/%zu",
                 g_state.cfg.self_name, (unsigned long long)g_state.instance_id,
                 g_state.cfg.socket_path,
                 *g_state.cfg.bind_address ? g_state.cfg.bind_address : "*", g_state.cfg.port,
                 g_metrics_fd >= 0 ? g_state.cfg.metrics_bind_address : "-",
                 g_metrics_fd >= 0 ? g_state.cfg.metrics_port : 0,
                 g_state.quorum_needed, lcs_config_host_count(&g_state.cfg));
    lcs_log_info("peer protocol supported=%u-%u effective=%u",
                 LCS_PEER_PROTO_MIN_VERSION, LCS_PEER_PROTO_VERSION,
                 g_state.effective_protocol_version);
    if (g_state.voting_not_before_ms > g_state.started_ms)
        lcs_log_info("restart recovery active; lease voting disabled for %llu ms and until state sync reaches %u votes",
                     (unsigned long long)lcs_config_runtime_recovery_ms(&g_state.config_runtime, &g_state.cfg),
                     g_state.quorum_needed);
}

/* Returns -1 when the daemon cannot continue. */
static int run_daemon_loop(int epoll_fd)
{
    scheduler_t sched = {
        .epoll_fd = epoll_fd,
        .cli_server_fd = g_cli_server_fd,
        .metrics_fd = g_metrics_fd,
    };

    // Main loop
    while (!g_stop && !(g_state.config_runtime.removed_revision && config_manager_may_leave()))
    {
        if (g_reload)
        {
            g_reload = 0;
            peer_dns_refresh_request();
            config_reload_request();
        }
        if (scheduler_run_once(&sched) != 0 || config_manager_failed())
            return -1;
    }
    if (g_stop)
        lcs_log_info("received signal - shutting down");
    return 0;
}

static void block_stop_signals(int how)
{
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM); sigaddset(&signals, SIGINT);
    (void)sigprocmask(how, &signals, NULL);
}

/* Replace this process by a fresh one, which keeps its PID and terminal. The
 * state directory now describes another role for this host. */
static int restart_daemon(const daemon_options_t *opts)
{
    /* A stop which arrives from here on waits for the new process and ends it. */
    block_stop_signals(SIG_BLOCK);
    if (g_stop)
        return 0;
    (void)signal(SIGHUP, SIG_IGN);
    char *argv[16]; int argc = 0;
    argv[argc++] = (char *)opts->program; argv[argc++] = "--config"; argv[argc++] = (char *)opts->config_path;
    if (opts->no_syslog) argv[argc++] = "--no-syslog";
    if (opts->no_timestamp) argv[argc++] = "--no-timestamp";
    for (int i = 0; i < opts->verbosity && i < 4; i++) argv[argc++] = "--verbose";
    argv[argc] = NULL;
    /* The new process would not know the workers which were just cancelled. */
    for (int i = 0; i < 100 && waitpid(-1, NULL, WNOHANG) >= 0; i++)
        usleep(10000);
    execv("/proc/self/exe", argv);
    lcs_log_error("cannot restart: %s", strerror(errno));
    return 1;
}

static int wait_for_cluster(const daemon_options_t *opts)
{
    int result = -1;
    if (install_signal_handlers() == 0 && lcs_init_open_sockets() == 0)
    {
        if (write_pidfile(g_state.cfg.pidfile_path) == 0)
            result = lcs_waiting_run(&g_state.config_bootstrap, &g_state.cfg, g_cli_server_fd, g_tcp_fd, &g_stop);
        close_listener_fds();
        unlink(g_state.cfg.socket_path);
        if (*g_state.cfg.pidfile_path)
            unlink(g_state.cfg.pidfile_path);
    }
    lcs_config_bootstrap_close(&g_state.config_bootstrap);
    lcs_log_close();
    return result > 0 ? restart_daemon(opts) : result < 0;
}

/* Returns false while old state must be kept, because something still runs or
 * the storage writer has not finished. */
static bool leave_cluster(bool drained)
{
    char error[256] = "local resources did not stop";
    if (drained && lcs_membership_discard(&g_state.config_bootstrap, error, sizeof(error)) == 0)
        return true;
    lcs_log_error("cannot leave the cluster yet: %s", error);
    return false;
}

static bool shutdown_daemon(int epoll_fd)
{
    scheduler_t sched = {
        .epoll_fd = epoll_fd,
        .cli_server_fd = g_cli_server_fd,
        .metrics_fd = g_metrics_fd,
    };
    g_state.stopping = true;
    cli_server_fail_mutations(epoll_fd);
    config_manager_stop();
    config_peer_stop();
    resources_begin_graceful_shutdown(epoll_fd);
    uint64_t shutdown_deadline_ms = lcs_now_ms() + ((uint64_t)g_state.cfg.hook_timeout_ms * 2u) + resources_service_operation_timeout_ms() + g_state.cfg.peer_timeout_ms + 100u;
    while ((!resources_graceful_shutdown_complete() || (!config_peer_stopped() || !config_manager_stopped())) &&
        (lcs_now_ms() < shutdown_deadline_ms || resources_service_stopping()))
    {
        if (scheduler_run_shutdown_once(&sched) != 0)
            break;
    }
    if (g_state.config_runtime.removed_revision && resources_graceful_shutdown_complete())
    {
        lcs_log_warn("this host was removed from cluster %s; it stopped its resources and waits to be added again",
                     g_state.cfg.cluster_name);
        uint64_t announce_until_ms = lcs_now_ms() + 2000u;
        while (!config_peer_announce_leave(epoll_fd) && lcs_now_ms() < announce_until_ms)
            if (scheduler_run_shutdown_once(&sched) != 0)
                break;
        /* Their majority may still need the vote of this host. */
        uint64_t vote_until_ms = lcs_now_ms() + (uint64_t)g_state.cfg.lease_ms + g_state.cfg.peer_timeout_ms + 5000u;
        while (!config_peer_left() && lcs_now_ms() < vote_until_ms)
            if (scheduler_run_shutdown_once(&sched) != 0)
                break;
    }
    if (!resources_graceful_shutdown_complete())
        lcs_log_warn("graceful shutdown drain timed out; local resources are stopped where possible but release quorum was not confirmed");
    bool storage_stopped = config_peer_stopped() && config_manager_stopped();
    if (!storage_stopped)
        lcs_log_error("configuration writer has not exited; retaining state handles until process exit instead of reopening storage");
    resources_finish_graceful_shutdown();
    peer_dns_refresh_cancel();
    for (size_t i = 0; i < g_state.cfg.node_count; i++)
    {
        if ((int)i != g_state.self_index && g_state.peers[i].fd >= 0)
            peer_close_connection(epoll_fd, (int)i, false, NULL);
    }
    for (size_t i = 0; i < LCS_HANDSHAKE_MAX; i++)
    {
        if (g_state.handshakes[i].active)
            handshake_close(epoll_fd, (int)i, "shutdown");
    }
    cli_server_close_all(epoll_fd);
    lcs_metrics_close_all();
    close(epoll_fd);
    close_listener_fds();
    unlink(g_state.cfg.socket_path);
    if (*g_state.cfg.pidfile_path)
        unlink(g_state.cfg.pidfile_path);
    lcs_log_info("lcsd stopped");
    lcs_log_close();
    return storage_stopped;
}

static void close_startup_storage(void)
{
    config_manager_stop(); config_peer_stop();
    config_peer_shutdown_process(); config_manager_shutdown_process();
    /* No recovery process has been scheduled before the daemon loop. */
    if (config_manager_stopped() && config_peer_stopped())
    {
        (void)config_manager_close();
        lcs_config_runtime_close(&g_state.config_runtime);
        lcs_config_bootstrap_close(&g_state.config_bootstrap);
    }
}

int main(int argc, char **argv)
{
    /* A reload means nothing until the handlers exist, and must not end lcsd. */
    (void)signal(SIGHUP, SIG_IGN);
    block_stop_signals(SIG_UNBLOCK);
    daemon_options_t opts;
    daemon_options_init(&opts);
    parse_daemon_args(argc, argv, &opts);
    
    if (opts.exit_now)
        return opts.exit_code;

    opts.program = argv[0];
    /* Restarting in place must find the same file after changing directory. */
    char *config_path = realpath(opts.config_path, NULL);
    if (config_path)
        opts.config_path = config_path;
    if (load_daemon_config(&opts) != 0)
        return 1;

    if (enter_runtime_mode(&opts) != 0)
        return 1;

    bool syslog_enabled = open_daemon_log(&opts);
    char bootstrap_error[256];
    if (lcs_config_bootstrap_open_storage(&g_state.config_bootstrap, opts.config_path,
                                          bootstrap_error, sizeof(bootstrap_error)))
    {
        lcs_log_error("cannot prepare resource configuration: %s", bootstrap_error);
        lcs_log_close();
        return 1;
    }
    /* Conversion writes the record first. Until its frozen definitions follow,
     * an INI file which lists the members still describes the cluster. */
    struct stat frozen;
    int waiting = lcs_membership_waiting(&g_state.config_bootstrap.state, bootstrap_error, sizeof(bootstrap_error));
    bool listed = !waiting && g_state.cfg.node_count && fstatat(g_state.config_bootstrap.state.directory_fd, "activation.json",
        &frozen, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
    const lcs_config_t *file = &g_state.cfg;
    struct { uint32_t lease_ms, renew_ms, peer_timeout_ms; } given = {file->lease_ms, file->renew_ms, file->peer_timeout_ms};
    int identity = waiting < 0 ? -1 : listed || waiting ? 1 : lcs_cluster_record_load(&g_state.config_bootstrap.state, &g_state.cfg, g_state.cfg.self_named,
                                           bootstrap_error, sizeof(bootstrap_error));
    if (waiting > 0 || (identity > 0 && !g_state.cfg.node_count))
        return wait_for_cluster(&opts);
    if (identity < 0)
    {
        lcs_log_error("%s", bootstrap_error);
        lcs_config_bootstrap_close(&g_state.config_bootstrap);
        lcs_log_close();
        return 1;
    }
    /* "cluster init" leaves only an identity behind. */
    g_first_start = identity == 0 && fstatat(g_state.config_bootstrap.state.directory_fd, "activation.json",
        &frozen, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
    if (g_state.cfg.ignored_sections)
        lcs_log_info("hosts and resources are managed with lcs commands; %zu other sections in %s are not used",
                     g_state.cfg.ignored_sections, opts.config_path);
    if (lcs_config_runtime_open(&g_state.config_runtime, &g_state.config_bootstrap.state,
                                &g_state.cfg, bootstrap_error, sizeof(bootstrap_error)))
    {
        lcs_log_error("cannot recover distributed resource configuration: %s", bootstrap_error);
        lcs_config_bootstrap_close(&g_state.config_bootstrap);
        lcs_log_close();
        return 1;
    }
    /* The committed hosts and timing replace those the cluster began with. */
    const lcs_config_t *hosts = g_state.config_runtime.base;
    if (hosts && hosts->dynamic_hosts)
        lcs_resource_config_adopt_cluster(&g_state.cfg, hosts, hosts->hosts_revision);
    if (identity == 0 && ((given.lease_ms != LCS_DEFAULT_LEASE_MS && given.lease_ms != g_state.cfg.lease_ms) ||
        (given.renew_ms != LCS_DEFAULT_RENEW_MS && given.renew_ms != g_state.cfg.renew_ms) ||
        (given.peer_timeout_ms != LCS_DEFAULT_PEER_TIMEOUT_MS && given.peer_timeout_ms != g_state.cfg.peer_timeout_ms)))
        lcs_log_warn("lease timing in %s differs from the cluster's and is not used: lease_ms=%u renew_ms=%u peer_timeout_ms=%u apply; change them with lcs cluster set",
                     opts.config_path, g_state.cfg.lease_ms, g_state.cfg.renew_ms, g_state.cfg.peer_timeout_ms);
    initialize_daemon_state();
    config_reload_init(opts.config_path);
    log_startup_config(&opts, syslog_enabled);
    group_log_strict_warnings();
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
        for (size_t j = i + 1; j < g_state.cfg.resource_count; j++)
            if (lcs_config_same_backend(&g_state.cfg.resources[i], &g_state.cfg.resources[j]))
                lcs_log_warn("resources %s and %s use the same address or systemd unit, which can then run on two hosts",
                             g_state.cfg.resources[i].name, g_state.cfg.resources[j].name);
    for (size_t i = 0; i < g_state.cfg.resource_count; i++)
    {
        const lcs_resource_config_t *resource = &g_state.cfg.resources[i];
        if (!lcs_config_backend_usable(resource))
            lcs_log_warn("resource %s has an unsuitable %s", resource->name, resource->type == LCS_RESOURCE_VIP ? "address" : "systemd unit");
    }
    if (g_state.config_runtime.requires_recovery)
    {
        bool frozen = g_state.config_runtime.activation.phase == LCS_CONFIG_ACTIVATION_FROZEN ||
            lcs_config_runtime_initialization_prepared(&g_state.config_runtime) ||
            lcs_config_runtime_activation_pending(&g_state.config_runtime);
        int result = frozen ? config_peer_resume_frozen(bootstrap_error, sizeof(bootstrap_error)) :
            config_manager_prepare(bootstrap_error, sizeof(bootstrap_error));
        if (result)
        {
            lcs_log_error("persisted distributed resource configuration requires activation-aware recovery: %s", bootstrap_error);
            close_startup_storage(); lcs_log_close(); return 1;
        }
        if (frozen)
            lcs_log_info("durable resource freeze resumed; coordination available, resource voting and placement remain fenced");
    }
    else
    {
        if (lcs_config_bootstrap_prepare(&g_state.config_bootstrap, &g_state.cfg, bootstrap_error, sizeof(bootstrap_error)))
        {
            lcs_log_error("cannot prepare resource configuration: %s", bootstrap_error);
            close_startup_storage(); lcs_log_close(); return 1;
        }
        g_state.config_bootstrap_initialized = true;
        lcs_log_info("resources come from the configuration file until all nodes support dynamic configuration");
    }

    if (config_peer_refresh())
    {
        lcs_log_error("cannot prepare configuration peer metadata");
        close_startup_storage();
        lcs_log_close();
        return 1;
    }
    int epoll_fd = -1;
    if (setup_runtime(&epoll_fd) != 0)
    {
        close_startup_storage();
        lcs_log_close();
        return 1;
    }

    config_manager_attach(epoll_fd);
    log_daemon_started();
    bool failed = run_daemon_loop(epoll_fd) != 0;
    bool leaving = g_state.config_runtime.removed_revision && !g_stop;
    bool storage_stopped = shutdown_daemon(epoll_fd);
    bool drained = resources_graceful_shutdown_complete();
    /* A not-yet-reaped child still owns inherited storage/lock descriptors.
     * Leave the matching parent handles intact until process exit as well. */
    if (storage_stopped)
    {
        (void)config_manager_close();
        lcs_config_runtime_close(&g_state.config_runtime);
        if (leaving)
            (void)leave_cluster(drained);
        lcs_config_bootstrap_close(&g_state.config_bootstrap);
        if (leaving) /* Otherwise clean up again; former peers repeat the notice. */
            return restart_daemon(&opts);
    }
    return storage_stopped && !failed && !config_manager_failed() ? 0 : 1;
}
