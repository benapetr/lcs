// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal systemd on a private D-Bus socket. Usage: fake_systemd SOCKET STATE LOG
// STATE holds the unit state, and optionally the ID of its waiting job.
// STATE.StartUnit and STATE.StopUnit, if present, hold the seconds which that takes.
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

static const char *state_path, *log_path;

static void append(const char *text)
{
    FILE *file = fopen(log_path, "a");
    if (file) { fprintf(file, "%s\n", text); fclose(file); }
}
static void set_state(const char *text)
{
    char next[4096];
    snprintf(next, sizeof(next), "%s.new", state_path);
    FILE *file = fopen(next, "w");
    if (file) { fprintf(file, "%s\n", text); fclose(file); rename(next, state_path); }
}
static int handle(sd_bus_message *m, void *data, sd_bus_error *error)
{
    (void)data; (void)error;
    const char *member = sd_bus_message_get_member(m), *interface, *property;
    char state[32] = "inactive"; unsigned job = 0;
    FILE *file = fopen(state_path, "r");
    if (file) { if (fscanf(file, "%31s %u", state, &job) < 1) strcpy(state, "inactive"); fclose(file); }
    if (!member) return 0;
    if (!strcmp(member, "Hello")) sd_bus_reply_method_return(m, "s", ":1.1");
    else if (!strcmp(member, "GetUnit")) sd_bus_reply_method_return(m, "o", "/unit");
    else if (!strcmp(member, "Get"))
    {
        if (sd_bus_message_read(m, "ss", &interface, &property) < 0) return -1;
        if (!strcmp(property, "Job")) sd_bus_reply_method_return(m, "v", "(uo)", job, job ? "/job" : "/");
        else sd_bus_reply_method_return(m, "v", "s", state);
    }
    else if (!strcmp(member, "StartUnit") || !strcmp(member, "StopUnit"))
    {
        bool start = !strcmp(member, "StartUnit");
        char path[4096]; unsigned seconds = 0;
        snprintf(path, sizeof(path), "%s.%s", state_path, member);
        file = fopen(path, "r");
        if (file) { if (fscanf(file, "%u", &seconds) != 1) seconds = 0; fclose(file); }
        append(member);
        if (seconds && !strcmp(state, "deactivating") && !start) seconds = 0; /* The job exists. */
        else if (seconds)
        {
            set_state(start ? "activating 1" : "deactivating 1");
            if (!fork())
            {
                sleep(seconds);
                file = fopen(state_path, "r"); /* Unless the job was replaced or the unit killed. */
                if (!file || fscanf(file, "%31s", state) != 1 || strcmp(state, start ? "activating" : "deactivating")) _exit(0);
                set_state(start ? "active" : "inactive"); _exit(0);
            }
        }
        else set_state(start ? "active" : "inactive");
        sd_bus_reply_method_return(m, "o", "/job");
    }
    else if (!strcmp(member, "KillUnit"))
    {
        append(member); set_state("failed");
        sd_bus_reply_method_return(m, NULL);
    }
    else return 0;
    return 1;
}
int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    state_path = argv[2]; log_path = argv[3];
    signal(SIGCHLD, SIG_IGN);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(argv[1]) >= sizeof(address.sun_path)) return 2;
    strcpy(address.sun_path, argv[1]);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 16)) return 1;
    for (;;)
    {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) continue;
        if (fork()) { close(fd); continue; }
        sd_bus *bus; sd_id128_t id;
        if (sd_id128_randomize(&id) < 0 || sd_bus_new(&bus) < 0 || sd_bus_set_fd(bus, fd, fd) < 0 ||
            sd_bus_set_server(bus, 1, id) < 0 || sd_bus_set_anonymous(bus, 1) < 0 || sd_bus_set_trusted(bus, 1) < 0 ||
            sd_bus_add_filter(bus, NULL, handle, NULL) < 0 || sd_bus_start(bus) < 0) return 1;
        for (int rc; (rc = sd_bus_process(bus, NULL)) >= 0;)
            if (!rc && sd_bus_wait(bus, UINT64_MAX) < 0) break;
        return 0;
    }
}
