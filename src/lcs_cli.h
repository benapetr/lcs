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

extern bool cli_quiet; /* Connection failures are expected for now. */
int connect_socket(const char *path);
void print_json_string(FILE *out, const char *value);
const char *diagnostic_message(uint16_t code);
void diagnostic_print(FILE *out, const lcs_diagnostic_t *diagnostic);
void print_cli_response_json(bool ok, const char *message, const lcs_diagnostic_t *diagnostic);
int decode_cli_simple(const void *payload, size_t length, int32_t *status, char *message, size_t cap, lcs_diagnostic_t *diagnostic);
int cli_submit(const char *socket_path, const lcs_config_mutation_t *request, const char *import_document,
               size_t import_length, lcs_config_mutation_result_t *response);
void cli_new_request_id(char id[LCS_CONFIG_REQUEST_MAX + 1]);
/* NULL on failure. message is set unless the code says that no usable answer came. */
char *cli_export(const char *socket_path, uint8_t selection, uint32_t *total, char message[256], lcs_diagnostic_t *diagnostic);
int cli_host_states(const char *socket_path, cli_host_states_t *states);

/* Return 2 for wrong usage. */
int cmd_host(const char *socket_path, int argc, char **argv, bool force, bool json_output);
int cmd_cluster(const char *socket_path, int argc, char **argv, bool json_output);
#endif
