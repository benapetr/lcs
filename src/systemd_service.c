// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Petr Bena <petr@bena.rocks>

#include "systemd_service.h"
#include "backend_result.h"

#include "log.h"
#include "worker.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static bool systemd_test_stop_failed(void)
{
    const char *fail_file = getenv("LCS_SYSTEMD_FAIL_STOP_FILE");
    return getenv("LCS_SYSTEMD_FAIL_STOP") != NULL ||
           (fail_file && *fail_file && access(fail_file, F_OK) == 0);
}

#ifdef HAVE_SYSTEMD
#include <systemd/sd-bus.h>
#include <unistd.h>

static bool service_state_running(const char *state)
{
    return !strcmp(state, "active") || !strcmp(state, "reloading") || !strcmp(state, "refreshing");
}

/* busy, if given, tells that systemd is about to change the state. */
static int service_get_active_state(sd_bus *bus, const lcs_resource_config_t *res, char **state, bool *busy)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    char *unit_path = NULL;
    if (busy)
        *busy = false;
    int rc = sd_bus_call_method(bus,
                                "org.freedesktop.systemd1",
                                "/org/freedesktop/systemd1",
                                "org.freedesktop.systemd1.Manager",
                                "GetUnit",
                                &err,
                                &reply,
                                "s",
                                res->systemd_unit);
    if (rc < 0)
    {
        if (sd_bus_error_has_name(&err, "org.freedesktop.systemd1.NoSuchUnit"))
        {
            /* An installed but currently unloaded unit is already inactive. */
            *state = strdup("inactive");
            sd_bus_error_free(&err);
            return *state ? 0 : -1;
        }
        lcs_log_warn("systemd GetUnit failed for service %s unit=%s: %s",
                     res->name, res->systemd_unit,
                     err.message ? err.message : "D-Bus call failed");
        sd_bus_error_free(&err);
        return -1;
    }
    if (sd_bus_message_read(reply, "o", &unit_path) < 0)
    {
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        return -1;
    }
    unit_path = strdup(unit_path);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (!unit_path)
        return -1;

    err = SD_BUS_ERROR_NULL;
    rc = sd_bus_get_property_string(bus,
                                    "org.freedesktop.systemd1",
                                    unit_path,
                                    "org.freedesktop.systemd1.Unit",
                                    "ActiveState",
                                    &err,
                                    state);
    if (rc < 0)
    {
        lcs_log_warn("systemd ActiveState failed for service %s unit=%s: %s",
                     res->name, res->systemd_unit,
                     err.message ? err.message : "D-Bus property failed");
        free(unit_path);
        sd_bus_error_free(&err);
        return -1;
    }
    if (busy)
    {
        uint32_t job = 1;
        reply = NULL;
        if (sd_bus_get_property(bus, "org.freedesktop.systemd1", unit_path, "org.freedesktop.systemd1.Unit",
                                "Job", NULL, &reply, "(uo)") >= 0)
            (void)sd_bus_message_read(reply, "(uo)", &job, NULL);
        sd_bus_message_unref(reply);
        *busy = job != 0;
    }
    free(unit_path);
    sd_bus_error_free(&err);
    return 0;
}

/* systemd ends every job in the time which the unit allows (TimeoutStartSec=,
 * TimeoutStopSec=). Without a job the state is final. */
static int service_wait_state(sd_bus *bus, const lcs_resource_config_t *res, bool want_active)
{
    for (unsigned settled = 0; settled < 3;)
    {
        char *state = NULL;
        bool busy;
        if (service_get_active_state(bus, res, &state, &busy) != 0)
            return -1;
        bool done = want_active ?
                    service_state_running(state) :
                    (strcmp(state, "inactive") == 0 || strcmp(state, "failed") == 0);
        free(state);
        if (done)
            return 0;
        settled = busy ? 0 : settled + 1;
        usleep(100000);
    }
    lcs_log_warn("systemd service %s unit=%s did not reach %s state",
                 res->name, res->systemd_unit, want_active ? "active" : "inactive");
    return -1;
}

static int service_call_unit_method(const lcs_resource_config_t *res, const char *method, bool wait_active)
{
    sd_bus *bus = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    const char *job = NULL;
    int rc = sd_bus_open_system(&bus);
    if (rc < 0)
    {
        lcs_log_warn("systemd D-Bus connect failed for service %s unit=%s rc=%d",
                     res->name, res->systemd_unit, rc);
        return -1;
    }

    rc = sd_bus_call_method(bus,
                            "org.freedesktop.systemd1",
                            "/org/freedesktop/systemd1",
                            "org.freedesktop.systemd1.Manager",
                            method,
                            &err,
                            &reply,
                            "ss",
                            res->systemd_unit,
                            "replace");
    if (rc < 0)
    {
        lcs_log_warn("systemd %s failed for service %s unit=%s: %s",
                     method, res->name, res->systemd_unit,
                     err.message ? err.message : "D-Bus call failed");
        bool absent = sd_bus_error_has_name(&err, "org.freedesktop.systemd1.NoSuchUnit");
        bool permanent = absent || sd_bus_error_has_name(&err, "org.freedesktop.systemd1.UnitMasked") ||
            sd_bus_error_has_name(&err, "org.freedesktop.DBus.Error.AccessDenied") ||
            sd_bus_error_has_name(&err, "org.freedesktop.DBus.Error.InvalidArgs");
        sd_bus_error_free(&err);
        sd_bus_unref(bus);
        return absent && !wait_active ? 0 : permanent ? LCS_BACKEND_PERMANENT : LCS_BACKEND_RETRY;
    }
    (void)sd_bus_message_read(reply, "o", &job);
    lcs_log_info("systemd %s requested for service %s unit=%s job=%s",
                 method, res->name, res->systemd_unit, job ? job : "-");
    sd_bus_message_unref(reply);
    if (service_wait_state(bus, res, wait_active) != 0)
    {
        sd_bus_error_free(&err);
        sd_bus_unref(bus);
        return -1;
    }
    sd_bus_error_free(&err);
    sd_bus_unref(bus);
    return 0;
}

static int systemd_service_start_sync(const lcs_resource_config_t *res)
{
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
    {
        lcs_log_info("dry-run systemd start service %s unit=%s", res->name, res->systemd_unit);
        return 0;
    }
    return service_call_unit_method(res, "StartUnit", true);
}

static int systemd_service_stop_sync(const lcs_resource_config_t *res)
{
    if (systemd_test_stop_failed())
    {
        lcs_log_warn("forced systemd stop failure for service %s unit=%s", res->name, res->systemd_unit);
        return -1;
    }
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
    {
        lcs_log_info("dry-run systemd stop service %s unit=%s", res->name, res->systemd_unit);
        return 0;
    }
    sd_bus *bus = NULL;
    char *state = NULL;
    int rc = sd_bus_open_system(&bus);
    if (rc < 0)
    {
        lcs_log_warn("systemd D-Bus connect failed for service %s unit=%s rc=%d",
                     res->name, res->systemd_unit, rc);
        return -1;
    }
    bool busy = false;
    rc = service_get_active_state(bus, res, &state, &busy);
    /* A waiting restart would start it again; StopUnit cancels that. */
    if (rc == 0 && !busy &&
        (strcmp(state, "inactive") == 0 || strcmp(state, "failed") == 0))
    {
        lcs_log_info("systemd service %s unit=%s already stopped state=%s",
                     res->name, res->systemd_unit, state);
        free(state);
        sd_bus_unref(bus);
        return 0;
    }
    free(state);
    sd_bus_unref(bus);
    if (rc != 0)
        return -1;
    return service_call_unit_method(res, "StopUnit", false);
}

static int systemd_service_kill_sync(const lcs_resource_config_t *res)
{
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
    {
        lcs_log_info("dry-run systemd kill service %s unit=%s", res->name, res->systemd_unit);
        return 0;
    }
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0)
        return -1;
    /* The stop job, usually there already, prevents a restart by the unit. */
    (void)sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                             "StopUnit", NULL, NULL, "ss", res->systemd_unit, "replace");
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int rc = sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                                "KillUnit", &err, NULL, "ssi", res->systemd_unit, "all", (int32_t)SIGKILL);
    if (rc < 0) /* Also when nothing was left to kill. */
        lcs_log_debug("systemd KillUnit for service %s unit=%s: %s", res->name, res->systemd_unit, err.message ? err.message : "D-Bus call failed");
    sd_bus_error_free(&err);
    sd_bus_unref(bus);
    return rc < 0 ? -1 : 0;
}

static int systemd_service_is_active_sync(const lcs_resource_config_t *res)
{
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
        return 1;
    sd_bus *bus = NULL;
    char *state = NULL;
    int rc = sd_bus_open_system(&bus);
    if (rc < 0)
    {
        lcs_log_warn("systemd D-Bus connect failed for service %s unit=%s rc=%d",
                     res->name, res->systemd_unit, rc);
        return -1;
    }

    rc = service_get_active_state(bus, res, &state, NULL);
    if (rc < 0)
    {
        sd_bus_unref(bus);
        return -1;
    }
    bool active = service_state_running(state);
    free(state);
    sd_bus_unref(bus);
    return active ? 1 : 0;
}

#else

static int systemd_service_start_sync(const lcs_resource_config_t *res)
{
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
        return 0;
    lcs_log_warn("cannot start service %s unit=%s: built without systemd D-Bus support",
                 res->name, res->systemd_unit);
    return LCS_BACKEND_PERMANENT;
}

static int systemd_service_stop_sync(const lcs_resource_config_t *res)
{
    if (systemd_test_stop_failed())
        return LCS_BACKEND_RETRY;
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
        return 0;
    lcs_log_warn("cannot stop service %s unit=%s: built without systemd D-Bus support",
                 res->name, res->systemd_unit);
    return LCS_BACKEND_PERMANENT;
}

static int systemd_service_kill_sync(const lcs_resource_config_t *res)
{
    (void)res;
    return getenv("LCS_SYSTEMD_DRY_RUN") ? 0 : LCS_BACKEND_PERMANENT;
}

static int systemd_service_is_active_sync(const lcs_resource_config_t *res)
{
    if (getenv("LCS_SYSTEMD_DRY_RUN"))
        return 1;
    lcs_log_warn("cannot inspect service %s unit=%s: built without systemd D-Bus support",
                 res->name, res->systemd_unit);
    return LCS_BACKEND_PERMANENT;
}

#endif

typedef enum
{
    SYSTEMD_WORKER_START = 1,
    SYSTEMD_WORKER_STOP,
    SYSTEMD_WORKER_CHECK,
    SYSTEMD_WORKER_KILL,
} systemd_worker_action_t;

static void systemd_worker_test_delay(void)
{
    const char *value = getenv("LCS_SYSTEMD_DELAY_MS");
    if (!value || !*value)
        return;
    char *end = NULL;
    unsigned long delay_ms = strtoul(value, &end, 10);
    if (!end || *end != '\0' || delay_ms > 60000ul)
        return;
    usleep((useconds_t)(delay_ms * 1000ul));
}

static int systemd_service_spawn_worker(const lcs_resource_config_t *res, systemd_worker_action_t action, pid_t *pid)
{
    if (!res || !pid)
        return -1;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0)
    {
        lcs_worker_bind_parent(parent);
        (void)setpgid(0, 0);
        /* Do not keep daemon listeners or peer sockets alive if the parent
         * exits while this short-lived worker is waiting on systemd. */
        (void)close_range(3, ~0u, 0);
        lcs_log_forget_descriptors();
        if (action != SYSTEMD_WORKER_KILL)
            systemd_worker_test_delay();
        int result = -1;
        if (action == SYSTEMD_WORKER_START)
            result = systemd_service_start_sync(res);
        else if (action == SYSTEMD_WORKER_STOP)
            result = systemd_service_stop_sync(res);
        else if (action == SYSTEMD_WORKER_KILL)
            result = systemd_service_kill_sync(res);
        else
            result = systemd_service_is_active_sync(res);

        if (action == SYSTEMD_WORKER_CHECK && result > 0)
            _exit(1);
        if (result == 0)
            _exit(0);
        _exit(action == SYSTEMD_WORKER_CHECK ? 2 : (int)lcs_backend_exit(result) + 1);
    }
    (void)setpgid(child, child);
    *pid = child;
    return 0;
}

int lcs_systemd_service_start_async(const lcs_resource_config_t *res, pid_t *pid)
{
    return systemd_service_spawn_worker(res, SYSTEMD_WORKER_START, pid);
}

int lcs_systemd_service_stop_async(const lcs_resource_config_t *res, pid_t *pid)
{
    return systemd_service_spawn_worker(res, SYSTEMD_WORKER_STOP, pid);
}

int lcs_systemd_service_check_async(const lcs_resource_config_t *res, pid_t *pid)
{
    return systemd_service_spawn_worker(res, SYSTEMD_WORKER_CHECK, pid);
}

int lcs_systemd_service_kill_async(const lcs_resource_config_t *res, pid_t *pid)
{
    return systemd_service_spawn_worker(res, SYSTEMD_WORKER_KILL, pid);
}

int lcs_systemd_service_collect(pid_t pid, int *result)
{
    if (pid <= 0 || !result)
        return -1;
    int status = 0;
    pid_t rc;
    do
    {
        rc = waitpid(pid, &status, WNOHANG);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0)
        return 0;
    if (rc < 0)
        return -1;
    if (!WIFEXITED(status))
    {
        *result = -1;
        return 1;
    }
    int code = WEXITSTATUS(status);
    *result = code == 0 ? 0 : code == 1 ? 1 : lcs_backend_from_exit((unsigned)code - 1u);
    return 1;
}

void lcs_systemd_service_cancel(pid_t pid)
{
    if (pid <= 0)
        return;
    if (kill(-pid, SIGKILL) != 0)
        (void)kill(pid, SIGKILL);
}
