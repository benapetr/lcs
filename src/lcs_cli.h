// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LCS_CLI_H
#define LCS_CLI_H
#include "config_mutation_protocol.h"

/* Shared by the parts of the lcs command. */
typedef struct
{
    struct { char name[LCS_NAME_MAX + 1]; uint8_t state; } hosts[LCS_MAX_NODES];
    size_t count;
    bool quorum;
} cli_host_states_t;

void print_json_string(FILE *out, const char *value);
const char *diagnostic_message(uint16_t code);
void diagnostic_print(FILE *out, const lcs_diagnostic_t *diagnostic);
void print_cli_response_json(bool ok, const char *message, const lcs_diagnostic_t *diagnostic);
int decode_cli_simple(const void *payload, size_t length, int32_t *status, char *message, size_t cap, lcs_diagnostic_t *diagnostic);
int cli_submit(const char *socket_path, lcs_config_mutation_t *request, const char *import_document,
               size_t import_length, lcs_config_mutation_result_t *response);
/* Print why a command failed, and return its exit status. */
int cli_error(bool json_output, const char *format, ...) __attribute__((format(printf, 2, 3)));
int cli_failure(bool json_output, const lcs_diagnostic_t *diagnostic);
int cli_change_failure(bool json_output, const lcs_config_mutation_result_t *response);

/* These explain a failure in diagnostic, also when the daemon refused. */
int cli_exchange(const char *socket_path, uint16_t type, const void *request, size_t request_length, uint16_t answer_type,
                 unsigned char payload[LCS_MAX_FRAME], uint32_t *length, lcs_diagnostic_t *diagnostic);
char *cli_export(const char *socket_path, uint8_t selection, uint32_t *total, lcs_diagnostic_t *diagnostic);
int cli_host_states(const char *socket_path, cli_host_states_t *states, lcs_diagnostic_t *diagnostic);

/* Return CLI_USAGE for wrong usage, otherwise the exit status. */
#define CLI_USAGE (-1)
int cmd_host(const char *socket_path, int argc, char **argv, bool force, bool json_output);
int cmd_cluster(const char *socket_path, int argc, char **argv, bool json_output);
#endif
