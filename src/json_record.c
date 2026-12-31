// SPDX-License-Identifier: GPL-3.0-or-later
#include "json_record.h"
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>

int lcs_sha256_hex(const void *data, size_t length, char digest[65])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char hash[SHA256_DIGEST_LENGTH];
    if (!SHA256(data, length, hash))
        return -1;
    for (size_t i = 0; i < sizeof(hash); i++)
    {
        digest[2 * i] = hex[hash[i] >> 4];
        digest[2 * i + 1] = hex[hash[i] & 15];
    }
    digest[64] = '\0';
    return 0;
}

int lcs_json_digest(json_t *object, char digest[65])
{
    char *text = json_dumps(object, JSON_SORT_KEYS | JSON_COMPACT | JSON_ENSURE_ASCII);
    int result = text ? lcs_sha256_hex(text, strlen(text), digest) : -1;
    free(text);
    return result;
}

bool lcs_json_exact_keys(json_t *object, const char *const *keys)
{
    size_t count = 0;
    if (!json_is_object(object))
        return false;
    for (; keys[count]; count++)
        if (!json_object_get(object, keys[count]))
            return false;
    return json_object_size(object) == count;
}

char *lcs_json_seal(json_t *root)
{
    char digest[65];
    if (!root || lcs_json_digest(root, digest) || json_object_set_new(root, "checksum", json_string(digest)))
        return NULL;
    return json_dumps(root, JSON_SORT_KEYS | JSON_INDENT(2) | JSON_ENSURE_ASCII);
}

bool lcs_json_unseal(json_t *root)
{
    json_t *stored = json_object_get(root, "checksum");
    char expected[65], actual[65];
    if (json_string_length(stored) != 64)
        return false;
    memcpy(expected, json_string_value(stored), sizeof(expected));
    return !json_object_del(root, "checksum") && !lcs_json_digest(root, actual) &&
        !memcmp(expected, actual, sizeof(expected));
}
