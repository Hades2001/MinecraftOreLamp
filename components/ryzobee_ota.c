#include "ryzobee_ota.h"
#include "ryzobee_protocol.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/ecp.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

static void hex(const unsigned char *bytes, char *out)
{
    static const char alphabet[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        out[2*i] = alphabet[bytes[i] >> 4];
        out[2*i+1] = alphabet[bytes[i] & 15];
    }
    out[64] = 0;
}

esp_err_t ryzobee_ota_init(ryzobee_ota_config_t *config)
{
    config->key_id[0] = 0;
    if (!config->public_key || !*config->public_key) return ESP_OK;
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    unsigned char der[256], digest[32];
    int rc = mbedtls_pk_parse_public_key(&key, (const unsigned char *)config->public_key,
                                        strlen(config->public_key)+1);
    if (!rc && (!mbedtls_pk_can_do(&key, MBEDTLS_PK_ECDSA) ||
        mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(key)) != MBEDTLS_ECP_DP_SECP256R1)) rc = -1;
    int size = rc ? -1 : mbedtls_pk_write_pubkey_der(&key, der, sizeof(der));
    if (size > 0 && !mbedtls_sha256(der+sizeof(der)-size, size, digest, 0)) hex(digest, config->key_id);
    mbedtls_pk_free(&key);
    return config->key_id[0] ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static bool same_string(const cJSON *a, const cJSON *b, const char *field)
{
    return *ryzobee_string(a, field) && !strcmp(ryzobee_string(a, field), ryzobee_string(b, field));
}

static bool verify_manifest(const ryzobee_ota_config_t *config, const cJSON *data)
{
    const cJSON *signed_manifest = cJSON_GetObjectItemCaseSensitive(data, "signed_manifest");
    if (!cJSON_IsObject(signed_manifest) || cJSON_GetArraySize(signed_manifest) != 5 ||
        strcmp(ryzobee_string(signed_manifest, "protocol"), RYZOBEE_PROTOCOL) ||
        strcmp(ryzobee_string(signed_manifest, "algorithm"), "ECDSA-P256-SHA256-DER") ||
        strcmp(ryzobee_string(signed_manifest, "key_id"), config->key_id)) return false;
    const char *encoded = ryzobee_string(signed_manifest, "manifest_base64");
    const char *signature = ryzobee_string(signed_manifest, "signature_base64");
    if (!*encoded || strlen(encoded) > 8192 || !*signature || strlen(signature) > 128) return false;
    unsigned char *raw = malloc(6145);
    if (!raw) return false;
    unsigned char sig[96], digest[32];
    size_t length = 0, sig_length = 0;
    bool valid = false;
    cJSON *manifest = NULL;
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    if (mbedtls_base64_decode(raw, 6144, &length, (const unsigned char *)encoded, strlen(encoded)) ||
        mbedtls_base64_decode(sig, sizeof(sig), &sig_length, (const unsigned char *)signature, strlen(signature)) ||
        mbedtls_pk_parse_public_key(&key, (const unsigned char *)config->public_key, strlen(config->public_key)+1) ||
        mbedtls_sha256(raw, length, digest, 0) ||
        mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, digest, sizeof(digest), sig, sig_length)) goto done;
    raw[length] = 0;
    manifest = ryzobee_parse((const char *)raw, length);
    if (!manifest || cJSON_GetArraySize(manifest) != 8 ||
        strcmp(ryzobee_string(manifest, "protocol"), RYZOBEE_PROTOCOL) ||
        strcmp(ryzobee_string(manifest, "key_id"), config->key_id) ||
        strcmp(ryzobee_string(manifest, "image_format"), "esp-idf-app")) goto done;
    const char *fields[] = {"model", "hardware_version", "version", "sha256"};
    for (unsigned i = 0; i < sizeof(fields)/sizeof(fields[0]); ++i)
        if (!same_string(manifest, data, fields[i])) goto done;
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(manifest, "size");
    const cJSON *expected = cJSON_GetObjectItemCaseSensitive(data, "size");
    valid = cJSON_IsNumber(size) && cJSON_IsNumber(expected) && size->valuedouble == expected->valuedouble;
done:
    cJSON_Delete(manifest);
    mbedtls_pk_free(&key);
    free(raw);
    return valid;
}

const char *ryzobee_ota_validate(const ryzobee_ota_config_t *config, const cJSON *data)
{
    if (!cJSON_IsObject(data)) return "invalid_data";
    if (!cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(data, "simulated"))) return "simulated_not_allowed";
    if (strcmp(ryzobee_string(data, "protocol"), RYZOBEE_PROTOCOL)) return "unsupported_protocol";
    if (!config->key_id[0]) return "signing_key_not_installed";
    if (!*config->hardware_version) return "hardware_version_not_configured";
    if (strcmp(ryzobee_string(data, "model"), config->model) ||
        strcmp(ryzobee_string(data, "hardware_version"), config->hardware_version)) return "hardware_mismatch";
    if (!ryzobee_token(ryzobee_string(data, "version"), 31) ||
        !ryzobee_hex256(ryzobee_string(data, "sha256"))) return "invalid_metadata";
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(data, "size");
    if (!partition || !cJSON_IsNumber(size) || !isfinite(size->valuedouble) ||
        size->valuedouble < 288 || size->valuedouble > partition->size ||
        floor(size->valuedouble) != size->valuedouble) return "invalid_image_size";
    if (!ryzobee_download_url(ryzobee_string(data, "url"))) return "untrusted_download_url";
    time_t url_expires;
    if (!ryzobee_timestamp(ryzobee_string(data, "url_expires_at"), &url_expires)) return "invalid_url_expiry";
    if (!verify_manifest(config, data)) return "invalid_signature";
    return NULL;
}

const char *ryzobee_ota_download(const cJSON *data, time_t deadline,
    ryzobee_ota_progress_fn progress, void *context, const esp_partition_t **written)
{
    *written = NULL;
    time_t url_expires;
    if (!ryzobee_timestamp(ryzobee_string(data, "url_expires_at"), &url_expires) ||
        url_expires <= time(NULL)) return "url_refresh_required";
    const size_t expected = (size_t)cJSON_GetObjectItemCaseSensitive(data, "size")->valuedouble;
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    esp_http_client_config_t cfg = {
        .url = ryzobee_string(data, "url"),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .disable_auto_redirect = true,
        .buffer_size = 4096,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return "no_memory";
    char *buffer = malloc(4096);
    const char *error = "https_download_failed";
    esp_ota_handle_t ota = 0;
    bool ota_open = false;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    if (!buffer) { error = "no_memory"; goto done; }
    if (esp_http_client_open(http, 0) != ESP_OK) goto done;
    int64_t content_length = esp_http_client_fetch_headers(http);
    int status = esp_http_client_get_status_code(http);
    if (status == 401 || status == 403) { error = "url_refresh_required"; goto done; }
    if (status != 200) { error = "http_status_rejected"; goto done; }
    if (content_length < 0 || (content_length > 0 && content_length != expected)) {
        error = "image_length_mismatch"; goto done;
    }
    if (progress("downloading", 0, context) != ESP_OK) { error = "journal_write_failed"; goto done; }
    if (!partition || esp_ota_begin(partition, expected, &ota) != ESP_OK) { error = "ota_begin_failed"; goto done; }
    ota_open = true;
    if (mbedtls_sha256_starts(&sha, 0)) { error = "sha256_failed"; goto done; }
    size_t received = 0;
    int last_percent = 0;
    int64_t last_report = esp_timer_get_time();
    while (true) {
        if (time(NULL) >= deadline) { error = "task_expired"; goto done; }
        int count = esp_http_client_read(http, buffer, 4096);
        if (count < 0) goto done;
        if (!count) break;
        if (received + count > expected) { error = "image_length_mismatch"; goto done; }
        if (mbedtls_sha256_update(&sha, (const unsigned char *)buffer, count) ||
            esp_ota_write(ota, buffer, count) != ESP_OK) { error = "ota_write_failed"; goto done; }
        received += count;
        int percent = (int)(received * 90 / expected);
        if (percent >= last_percent + 5 || esp_timer_get_time() - last_report >= 5000000) {
            if (progress("downloading", percent, context) != ESP_OK) { error = "journal_write_failed"; goto done; }
            last_percent = percent;
            last_report = esp_timer_get_time();
        }
    }
    if (received != expected || !esp_http_client_is_complete_data_received(http)) {
        error = "image_length_mismatch"; goto done;
    }
    unsigned char digest[32];
    char digest_hex[65];
    if (mbedtls_sha256_finish(&sha, digest)) { error = "sha256_failed"; goto done; }
    hex(digest, digest_hex);
    if (strcmp(digest_hex, ryzobee_string(data, "sha256"))) { error = "sha256_mismatch"; goto done; }
    if (progress("installing", 95, context) != ESP_OK) { error = "journal_write_failed"; goto done; }
    esp_err_t finish = esp_ota_end(ota);
    ota_open = false; /* esp_ota_end frees the handle even on failure. */
    if (finish != ESP_OK) { error = "invalid_application_image"; goto done; }
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(partition, &desc) != ESP_OK ||
        !memchr(desc.version, 0, sizeof(desc.version)) ||
        strcmp(desc.version, ryzobee_string(data, "version")) ||
        !memchr(desc.project_name, 0, sizeof(desc.project_name)) ||
        strcmp(desc.project_name, esp_app_get_description()->project_name)) {
        error = "application_version_mismatch"; goto done;
    }
    *written = partition;
    error = NULL;
done:
    if (ota_open) esp_ota_abort(ota);
    mbedtls_sha256_free(&sha);
    free(buffer);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return error;
}
