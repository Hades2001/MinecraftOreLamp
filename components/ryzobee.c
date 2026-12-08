#include "ryzobee.h"
#include "ryzobee_protocol.h"
#include "ryzobee_ota.h"
#include "makerhub.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/time.h>
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#include "mqtt_client.h"

static const char *TAG = "ryzobee";
#define JOURNAL_COUNT 16

typedef struct {
    char id[37];
    char job[37];
    char state[16];
    char error[64];
    char version[32];
    unsigned char fingerprint[32];
    uint32_t target_address;
    int32_t progress;
    uint8_t ota;
    uint8_t restart;
    uint8_t reserved[2];
} task_record_t;

typedef struct {
    uint32_t version;
    uint32_t next;
    task_record_t records[JOURNAL_COUNT];
} journal_t;

typedef struct { char *json; size_t length; bool ota; } incoming_t;
static cJSON *identity;
static const cJSON *device;
static const char *device_id, *credential_id, *topic_prefix, *chain, *private_key, *mqtt_ca, *device_ca;
static char mac[18], boot_id[17], commands_topic[128], ota_topic[128];
static uint64_t sequence;
static ryzobee_ota_config_t ota_config;
static esp_mqtt_client_handle_t mqtt;
static QueueHandle_t inbox;
static nvs_handle_t state_nvs;
static journal_t journal;
static atomic_bool connected, ready, disconnect_requested;
static atomic_uint connection_epoch;
/* Only the MQTT task accesses assembly and subscription IDs. */
static int subscriptions[2];
static unsigned subscribed;
static incoming_t assembly;
static size_t assembly_received;
/* The cloud worker owns all mutable application state, including Flash writes. */
static cJSON *waiting_ota;
static task_record_t *waiting_record;
static time_t waiting_deadline;
static int64_t refresh_at;
static unsigned refresh_attempts;
static bool report_pending[JOURNAL_COUNT];

static int random_bytes(void *unused, unsigned char *out, size_t length)
{
    (void)unused;
    esp_fill_random(out, length);
    return 0;
}

static esp_err_t verify_identity(bool check_time)
{
    mbedtls_x509_crt cert, ca;
    mbedtls_pk_context key;
    mbedtls_x509_crt_init(&cert);
    mbedtls_x509_crt_init(&ca);
    mbedtls_pk_init(&key);
    uint32_t flags = 0;
    int rc = mbedtls_x509_crt_parse(&cert, (const unsigned char *)chain, strlen(chain)+1);
    if (!rc) rc = mbedtls_x509_crt_parse(&ca, (const unsigned char *)device_ca, strlen(device_ca)+1);
    if (!rc) rc = mbedtls_pk_parse_key(&key, (const unsigned char *)private_key,
        strlen(private_key)+1, NULL, 0, random_bytes, NULL);
    if (!rc) rc = mbedtls_pk_check_pair(&cert.pk, &key, random_bytes, NULL);
    if (!rc) {
        rc = mbedtls_x509_crt_verify(&cert, &ca, NULL, NULL, &flags, NULL, NULL);
        if (!check_time) {
            flags &= ~(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
            if (!flags && rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) rc = 0;
        }
    }
    bool cn_ok = false, san_ok = false;
    for (const mbedtls_x509_name *n = &cert.subject; n; n = n->next)
        if (MBEDTLS_OID_CMP(MBEDTLS_OID_AT_CN, &n->oid) == 0 &&
            n->val.len == strlen(credential_id) && !memcmp(n->val.p, credential_id, n->val.len)) cn_ok = true;
    char san[80];
    snprintf(san, sizeof(san), "urn:ryzobee:credential:%s", credential_id);
    for (const mbedtls_x509_sequence *s = &cert.subject_alt_names; s; s = s->next)
        if (s->buf.tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_UNIFORM_RESOURCE_IDENTIFIER) &&
            s->buf.len == strlen(san) && !memcmp(s->buf.p, san, s->buf.len)) san_ok = true;
    if (!cn_ok || !san_ok || mbedtls_x509_crt_get_ca_istrue(&cert) ||
        mbedtls_x509_crt_check_key_usage(&cert, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) ||
        mbedtls_x509_crt_check_extended_key_usage(&cert, MBEDTLS_OID_CLIENT_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH))) rc = -1;
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&cert);
    mbedtls_x509_crt_free(&ca);
    if (rc) ESP_LOGE(TAG, "Identity verification failed: code=%d flags=0x%" PRIx32, rc, flags);
    return rc ? ESP_ERR_INVALID_ARG : ESP_OK;
}

static esp_err_t load_identity(void)
{
    esp_err_t err = nvs_flash_init_partition("identity");
    if (err != ESP_OK) return err; /* Never erase credentials on an init error. */
    nvs_handle_t handle;
    err = nvs_open_from_partition("identity", "ryzobee", NVS_READONLY, &handle);
    if (err != ESP_OK) return err;
    size_t length = 0;
    err = nvs_get_blob(handle, "bundle", NULL, &length);
    char *raw = NULL;
    if (err == ESP_OK && length > 0 && length <= 32768) {
        raw = malloc(length+1);
        err = raw ? nvs_get_blob(handle, "bundle", raw, &length) : ESP_ERR_NO_MEM;
    } else if (err == ESP_OK) err = ESP_ERR_INVALID_SIZE;
    nvs_close(handle);
    if (err != ESP_OK) { free(raw); return err; }
    raw[length] = 0;
    identity = ryzobee_parse(raw, length);
    memset(raw, 0, length);
    free(raw);
    if (!identity) return ESP_ERR_INVALID_ARG;
    device = cJSON_GetObjectItemCaseSensitive(identity, "device");
    device_id = ryzobee_string(device, "device_id");
    credential_id = ryzobee_string(device, "credential_id");
    const cJSON *connection = cJSON_GetObjectItemCaseSensitive(device, "mqtt");
    topic_prefix = ryzobee_string(connection, "topic_prefix");
    char expected[100];
    snprintf(expected, sizeof(expected), "ryzobee/v1/devices/%s", credential_id);
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(connection, "port");
    if (!ryzobee_uuid(device_id) || !ryzobee_uuid(credential_id) ||
        strcmp(ryzobee_string(connection, "client_id"), credential_id) ||
        strcmp(topic_prefix, expected) || strcmp(ryzobee_string(connection, "host"), "mqtt.ryzobee.com") ||
        !cJSON_IsNumber(port) || port->valuedouble != 8883 ||
        strcmp(ryzobee_string(device, "model"), "ESP32-S3")) return ESP_ERR_INVALID_ARG;
    uint8_t base_mac[6];
    err = esp_efuse_mac_get_default(base_mac);
    if (err != ESP_OK) return err;
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
        base_mac[0], base_mac[1], base_mac[2], base_mac[3], base_mac[4], base_mac[5]);
    if (strcmp(mac, ryzobee_string(device, "mac"))) return ESP_ERR_INVALID_MAC;
    chain = ryzobee_string(identity, "client_chain");
    private_key = ryzobee_string(identity, "private_key");
    mqtt_ca = ryzobee_string(identity, "mqtt_ca");
    device_ca = ryzobee_string(identity, "device_ca");
    if (!*chain || !*private_key || !*mqtt_ca || !*device_ca) return ESP_ERR_INVALID_ARG;
    ota_config = (ryzobee_ota_config_t){
        .model = ryzobee_string(device, "model"),
        .hardware_version = ryzobee_string(identity, "hardware_version"),
        .public_key = ryzobee_string(identity, "ota_public_key"),
    };
    if (*ota_config.hardware_version && !ryzobee_token(ota_config.hardware_version, 80)) return ESP_ERR_INVALID_ARG;
    snprintf(commands_topic, sizeof(commands_topic), "%s/commands", topic_prefix);
    snprintf(ota_topic, sizeof(ota_topic), "%s/ota", topic_prefix);
    err = ryzobee_ota_init(&ota_config);
    return err == ESP_OK ? verify_identity(false) : err;
}

static esp_err_t save_journal(void)
{
    esp_err_t err = nvs_set_blob(state_nvs, "tasks_v1", &journal, sizeof(journal));
    return err == ESP_OK ? nvs_commit(state_nvs) : err;
}

/* Ownership of data is transferred even if publishing fails. */
static int publish(const char *suffix, cJSON *data)
{
    if (!data) return -1;
    if (!ready || esp_mqtt_client_get_outbox_size(mqtt) > 32768) { cJSON_Delete(data); return -1; }
    cJSON *root = cJSON_CreateObject();
    if (!root) { cJSON_Delete(data); return -1; }
    char topic[144], id[80], timestamp[32];
    struct tm utc;
    time_t now = time(NULL);
    gmtime_r(&now, &utc);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    snprintf(topic, sizeof(topic), "%s/%s", topic_prefix, suffix);
    snprintf(id, sizeof(id), "%s-%" PRIu64, boot_id, ++sequence);
    cJSON_AddNumberToObject(root, "schema_version", 1);
    cJSON_AddStringToObject(root, "message_id", id);
    cJSON_AddStringToObject(root, "device_id", device_id);
    cJSON_AddStringToObject(root, "mac", mac);
    cJSON_AddStringToObject(root, "timestamp", timestamp);
    cJSON_AddItemToObject(root, "data", data);
    char *raw = cJSON_PrintUnformatted(root);
    int message_id = raw ? esp_mqtt_client_enqueue(mqtt, topic, raw, 0, 1, false, true) : -1;
    cJSON_free(raw);
    cJSON_Delete(root);
    if (message_id < 0) ESP_LOGW(TAG, "Publish queue unavailable: %s", suffix);
    return message_id;
}

static void publish_state(void)
{
    cJSON *data = cJSON_CreateObject();
    if (!data) return;
    cJSON_AddStringToObject(data, "boot_id", boot_id);
    cJSON_AddNumberToObject(data, "seq", sequence+1);
    cJSON_AddBoolToObject(data, "online", true);
    cJSON_AddStringToObject(data, "firmware_version", esp_app_get_description()->version);
    cJSON_AddStringToObject(data, "model", ota_config.model);
    cJSON_AddStringToObject(data, "hardware_version", ota_config.hardware_version);
    cJSON_AddNumberToObject(data, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(data, "uptime_ms", esp_timer_get_time()/1000);
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) cJSON_AddNumberToObject(data, "rssi", ap.rssi);
    cJSON *ota = cJSON_AddObjectToObject(data, "ota");
    cJSON_AddStringToObject(ota, "protocol", RYZOBEE_PROTOCOL);
    cJSON *keys = cJSON_AddArrayToObject(ota, "key_ids");
    if (ota_config.key_id[0] && *ota_config.hardware_version)
        cJSON_AddItemToArray(keys, cJSON_CreateString(ota_config.key_id));
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    cJSON_AddNumberToObject(ota, "max_image_size", next ? next->size : 0);
    cJSON_AddBoolToObject(ota, "supports_rollback", true);
    cJSON_AddBoolToObject(ota, "ready", ota_config.key_id[0] && *ota_config.hardware_version && next);
    if (!ota_config.key_id[0]) cJSON_AddStringToObject(ota, "unavailable_reason", "signing_key_not_installed");
    else if (!*ota_config.hardware_version) cJSON_AddStringToObject(ota, "unavailable_reason", "hardware_version_not_configured");
    int id = publish("state", data);
    if (id >= 0) ESP_LOGI(TAG, "State queued: MQTT id=%d version=%s ota_ready=%d", id,
        esp_app_get_description()->version, ota_config.key_id[0] && *ota_config.hardware_version);
}

static void report(const task_record_t *record)
{
    cJSON *data = cJSON_CreateObject();
    if (!data) return;
    cJSON_AddStringToObject(data, "command_id", record->id);
    cJSON_AddStringToObject(data, "state", !record->ota && !strcmp(record->state, "rebooting") ? "accepted" : record->state);
    cJSON_AddNumberToObject(data, "progress", record->progress);
    if (*record->error) cJSON_AddStringToObject(data, "error", record->error);
    bool ota_success = record->ota && !strcmp(record->state, "succeeded");
    cJSON_AddStringToObject(data, "firmware_version", ota_success ? record->version : esp_app_get_description()->version);
    if (ota_success) cJSON_AddBoolToObject(data, "healthy", true);
    int id = publish(record->ota ? "ota/progress" : "ack", data);
    for (unsigned i = 0; i < JOURNAL_COUNT; ++i)
        if (record == &journal.records[i]) report_pending[i] = id < 0;
    ESP_LOGI(TAG, "%s %s: %s progress=%" PRId32 " error=%s MQTT id=%d",
        record->ota ? "OTA" : "Command", record->id, record->state, record->progress, record->error, id);
}

static esp_err_t transition(task_record_t *record, const char *stage, int percent, const char *error)
{
    strlcpy(record->state, stage, sizeof(record->state));
    strlcpy(record->error, error ? error : "", sizeof(record->error));
    record->progress = percent;
    esp_err_t err = save_journal();
    if (err == ESP_OK) report(record);
    else ESP_LOGE(TAG, "Task journal commit failed: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t ota_progress(const char *stage, int percent, void *context)
{
    static int64_t last_state;
    task_record_t *record = context;
    if (esp_timer_get_time() - last_state >= 30000000) {
        publish_state();
        last_state = esp_timer_get_time();
    }
    /* A URL refresh restarts the download, but business progress stays monotonic. */
    return transition(record, stage, percent < record->progress ? record->progress : percent, NULL);
}

static bool terminal(const task_record_t *record)
{
    return !strcmp(record->state, "succeeded") || !strcmp(record->state, "failed");
}

static void clear_waiting(void)
{
    cJSON_Delete(waiting_ota);
    waiting_ota = NULL;
    waiting_record = NULL;
    waiting_deadline = 0;
    refresh_attempts = 0;
}

static void refresh_url(void)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "event", "ota_url_refresh");
    cJSON_AddStringToObject(data, "command_id", waiting_record->id);
    if (publish("events", data) >= 0) {
        ++refresh_attempts;
        ESP_LOGI(TAG, "OTA URL refresh requested: %s attempt=%u", waiting_record->id, refresh_attempts);
    }
    refresh_at = esp_timer_get_time() + 65000000;
}

static void execute_ota(cJSON *root, task_record_t *record, time_t deadline)
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const esp_partition_t *written = NULL;
    const char *error = ryzobee_ota_download(data, deadline, ota_progress, record, &written);
    if (error && !strcmp(error, "url_refresh_required")) {
        if (refresh_attempts >= 3) {
            transition(record, "failed", record->progress, "url_expired_or_denied");
            clear_waiting();
            return;
        }
        cJSON *copy = cJSON_Duplicate(root, true);
        if (!copy) { transition(record, "failed", record->progress, "no_memory"); return; }
        cJSON_Delete(waiting_ota);
        waiting_ota = copy;
        waiting_record = record;
        waiting_deadline = deadline;
        refresh_url();
        return;
    }
    clear_waiting();
    if (error) { transition(record, "failed", record->progress, error); return; }
    record->target_address = written->address;
    if (transition(record, "rebooting", 99, NULL) != ESP_OK) return;
    if (esp_ota_set_boot_partition(written) != ESP_OK) {
        transition(record, "failed", 99, "boot_partition_failed"); return;
    }
    /* The journal is durable before boot selection. Never report success here. */
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

static bool fingerprint(const cJSON *root, bool ota, unsigned char hash[32])
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *manifest = cJSON_GetObjectItemCaseSensitive(data, "signed_manifest");
    /* Stable field order: a retransmission may reorder JSON object members.
     * URL and its expiry are deliberately outside the immutable identity. */
    const char *ota_fields[] = {"protocol", "model", "hardware_version", "version", "size", "sha256", "simulated"};
    const char *manifest_fields[] = {"protocol", "algorithm", "key_id", "manifest_base64", "signature_base64"};
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool ok = !mbedtls_sha256_starts(&sha, 0);
    unsigned count = ota ? 12 : 1;
    for (unsigned i = 0; i < count && ok; ++i) {
        const cJSON *field = ota ? (i < 7 ? cJSON_GetObjectItemCaseSensitive(data, ota_fields[i]) :
            cJSON_GetObjectItemCaseSensitive(manifest, manifest_fields[i-7])) :
            cJSON_GetObjectItemCaseSensitive(data, "action");
        char *raw = field ? cJSON_PrintUnformatted(field) : strdup("null");
        ok = raw && !mbedtls_sha256_update(&sha, (const unsigned char *)raw, strlen(raw)+1);
        cJSON_free(raw);
    }
    if (ok) ok = !mbedtls_sha256_finish(&sha, hash);
    mbedtls_sha256_free(&sha);
    return ok;
}

static void handle_message(incoming_t *message)
{
    cJSON *root = ryzobee_parse(message->json, message->length);
    if (!root) { ESP_LOGW(TAG, "Rejected malformed JSON"); return; }
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    const char *id = ryzobee_string(root, "command_id");
    const char *job = ryzobee_string(root, "job_id");
    const char *type = ryzobee_string(root, "type");
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 ||
        strcmp(ryzobee_string(root, "device_id"), device_id) || !ryzobee_uuid(id)) goto done;
    if (!message->ota && !strcmp(type, "certificate_renewal")) {
        ESP_LOGW(TAG, "Certificate renewal requires a new offline identity import in this firmware");
        goto done;
    }
    if (strcmp(type, message->ota ? "ota" : "command")) goto done;
    task_record_t rejection = {.ota = message->ota};
    strlcpy(rejection.id, id, sizeof(rejection.id));
    strlcpy(rejection.state, "failed", sizeof(rejection.state));
    time_t deadline;
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const char *error = NULL;
    if (!ryzobee_uuid(job) || !cJSON_IsObject(data)) error = "invalid_task";
    else if (!ryzobee_timestamp(ryzobee_string(root, "expires_at"), &deadline)) error = "invalid_expiry";
    if (error) { strlcpy(rejection.error, error, sizeof(rejection.error)); report(&rejection); goto done; }
    unsigned char digest[32];
    if (!fingerprint(root, message->ota, digest)) goto done;
    task_record_t *record = NULL;
    for (unsigned i = 0; i < JOURNAL_COUNT; ++i) if (!strcmp(journal.records[i].id, id)) {
        record = &journal.records[i]; break;
    }
    if (record) {
        if (record->ota != message->ota || strcmp(record->job, job) || memcmp(record->fingerprint, digest, 32)) {
            strlcpy(rejection.error, "command_id_conflict", sizeof(rejection.error));
            report(&rejection); goto done;
        }
        if (terminal(record)) { report(record); goto done; }
        /* A refreshed URL cannot extend the original task's authorization. */
        char deadline_key[16];
        snprintf(deadline_key, sizeof(deadline_key), "deadline%u", (unsigned)(record-journal.records));
        int64_t original_deadline;
        if (nvs_get_i64(state_nvs, deadline_key, &original_deadline) != ESP_OK) goto done;
        if (original_deadline < deadline) deadline = original_deadline;
        if (deadline <= time(NULL)) {
            transition(record, "failed", record->progress, "task_expired");
            if (record == waiting_record) clear_waiting();
            goto done;
        }
        if (record != waiting_record) { report(record); goto done; }
        error = ryzobee_ota_validate(&ota_config, data);
        if (error) { strlcpy(rejection.error, error, sizeof(rejection.error)); report(&rejection); goto done; }
        execute_ota(root, record, deadline);
        goto done;
    }
    if (deadline <= time(NULL)) {
        strlcpy(rejection.error, "task_expired", sizeof(rejection.error)); report(&rejection); goto done;
    }
    /* Ring eviction is safe after the original task's deadline. Store that
     * separately so IDs cannot be replayed while the task is still valid. */
    for (unsigned offset = 0; offset < JOURNAL_COUNT; ++offset) {
        unsigned i = (journal.next + offset) % JOURNAL_COUNT;
        task_record_t *candidate = &journal.records[i];
        char key[16];
        snprintf(key, sizeof(key), "deadline%u", i);
        int64_t previous_deadline = 0;
        esp_err_t err = nvs_get_i64(state_nvs, key, &previous_deadline);
        if (!candidate->id[0] || (terminal(candidate) && err == ESP_OK && previous_deadline < time(NULL))) {
            record = candidate;
            if (nvs_set_i64(state_nvs, key, (int64_t)deadline) != ESP_OK) { record = NULL; break; }
            journal.next = (i+1) % JOURNAL_COUNT;
            break;
        }
    }
    if (!record) {
        strlcpy(rejection.error, "task_journal_full", sizeof(rejection.error)); report(&rejection); goto done;
    }
    memset(record, 0, sizeof(*record));
    strlcpy(record->id, id, sizeof(record->id));
    strlcpy(record->job, job, sizeof(record->job));
    memcpy(record->fingerprint, digest, 32);
    record->ota = message->ota;
    if (message->ota) {
        error = waiting_record ? "ota_busy" : ryzobee_ota_validate(&ota_config, data);
        if (error) { transition(record, "failed", 0, error); goto done; }
        strlcpy(record->version, ryzobee_string(data, "version"), sizeof(record->version));
        if (transition(record, "accepted", 0, NULL) != ESP_OK) goto done;
        execute_ota(root, record, deadline);
    } else {
        const char *action = ryzobee_string(data, "action");
        bool get_info = !strcmp(action, "get_info");
        record->restart = !strcmp(action, "restart");
        if (!get_info && !record->restart) { transition(record, "failed", 0, "unsupported_action"); goto done; }
        if (record->restart && waiting_record) { transition(record, "failed", 0, "ota_busy"); goto done; }
        if (transition(record, "accepted", 0, NULL) != ESP_OK) goto done;
        if (get_info) { publish_state(); transition(record, "succeeded", 100, NULL); }
        else {
            /* Persist before the side effect; duplicate restart never resets twice. */
            if (transition(record, "rebooting", 99, NULL) != ESP_OK) goto done;
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_restart();
        }
    }
done:
    cJSON_Delete(root);
}

static void reset_assembly(void)
{
    free(assembly.json);
    memset(&assembly, 0, sizeof(assembly));
    assembly_received = 0;
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t event = event_data;
    switch (event_id) {
    case MQTT_EVENT_CONNECTED:
        connected = true;
        ready = false;
        subscribed = 0;
        subscriptions[0] = esp_mqtt_client_subscribe(mqtt, commands_topic, 1);
        subscriptions[1] = esp_mqtt_client_subscribe(mqtt, ota_topic, 1);
        if (subscriptions[0] < 0 || subscriptions[1] < 0) disconnect_requested = true;
        ESP_LOGI(TAG, "MQTT mTLS connected: credential=%s", credential_id);
        break;
    case MQTT_EVENT_SUBSCRIBED:
        if (event->data_len != 1 || !event->data || (unsigned char)event->data[0] != 1) {
            ESP_LOGE(TAG, "QoS 1 subscription rejected"); disconnect_requested = true; break;
        }
        for (unsigned i = 0; i < 2; ++i) if (event->msg_id == subscriptions[i]) subscribed |= 1u << i;
        if (subscribed == 3) {
            ready = true;
            ++connection_epoch;
            ESP_LOGI(TAG, "Both downlink subscriptions acknowledged (QoS 1)");
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        connected = false;
        ready = false;
        subscribed = 0;
        reset_assembly();
        ESP_LOGW(TAG, "MQTT disconnected; retrying with backoff");
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(TAG, "MQTT PUBACK id=%d (transport acknowledgement)", event->msg_id);
        break;
    case MQTT_EVENT_ERROR:
        if (event->error_handle) ESP_LOGW(TAG, "MQTT error type=%d TLS=%d verify=0x%x",
            event->error_handle->error_type, event->error_handle->esp_tls_last_esp_err,
            event->error_handle->esp_tls_cert_verify_flags);
        break;
    case MQTT_EVENT_DATA:
        if (event->current_data_offset == 0) {
            reset_assembly();
            if (event->retain || event->total_data_len <= 0 || event->total_data_len > RYZOBEE_MAX_MESSAGE ||
                !event->topic || event->topic_len <= 0) break;
            bool command = event->topic_len == strlen(commands_topic) &&
                !memcmp(event->topic, commands_topic, event->topic_len);
            bool ota = event->topic_len == strlen(ota_topic) && !memcmp(event->topic, ota_topic, event->topic_len);
            if (!command && !ota) break;
            assembly.json = malloc(event->total_data_len+1);
            if (!assembly.json) break;
            assembly.length = event->total_data_len;
            assembly.ota = ota;
        }
        if (!assembly.json) break;
        if (event->current_data_offset < 0 || (size_t)event->current_data_offset != assembly_received ||
            event->total_data_len != assembly.length || event->data_len <= 0 ||
            !event->data || assembly_received + event->data_len > assembly.length) {
            reset_assembly(); break;
        }
        memcpy(assembly.json + assembly_received, event->data, event->data_len);
        assembly_received += event->data_len;
        if (assembly_received == assembly.length) {
            assembly.json[assembly.length] = 0;
            if (xQueueSend(inbox, &assembly, 0) == pdTRUE) assembly.json = NULL;
            else ESP_LOGW(TAG, "Downlink queue full; waiting for platform redelivery");
            reset_assembly();
        }
        break;
    default: break;
    }
}

static esp_err_t recover_tasks(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    bool pending = esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY;
    for (unsigned i = 0; i < JOURNAL_COUNT; ++i) {
        task_record_t *r = &journal.records[i];
        if (!*r->id || terminal(r)) continue;
        bool booted = !strcmp(r->state, "rebooting");
        bool healthy = booted && (!r->ota || (r->target_address == running->address &&
            !strcmp(r->version, esp_app_get_description()->version)));
        if (pending && r->ota && !healthy) return esp_ota_mark_app_invalid_rollback_and_reboot();
        strlcpy(r->state, healthy ? "succeeded" : "failed", sizeof(r->state));
        strlcpy(r->error, healthy ? "" : (booted ? "rolled_back_or_boot_interrupted" : "interrupted"), sizeof(r->error));
        r->progress = healthy ? 100 : r->progress;
    }
    /* Local application/peripheral initialization succeeded before start(). */
    if (pending) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) return err;
        ESP_LOGI(TAG, "OTA boot health confirmed");
    }
    return save_journal();
}

static void startup_failed(const char *reason, esp_err_t error)
{
    ESP_LOGE(TAG, "%s: %s", reason, esp_err_to_name(error));
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t rollback = esp_ota_mark_app_invalid_rollback_and_reboot();
        ESP_LOGE(TAG, "Startup self-check failed; rollback unavailable: %s", esp_err_to_name(rollback));
    }
}

static bool valid_journal(void)
{
    if (journal.version != 1 || journal.next >= JOURNAL_COUNT) return false;
    for (unsigned i = 0; i < JOURNAL_COUNT; ++i) {
        const task_record_t *r = &journal.records[i];
        if (!memchr(r->id, 0, sizeof(r->id)) || !memchr(r->job, 0, sizeof(r->job)) ||
            !memchr(r->state, 0, sizeof(r->state)) || !memchr(r->error, 0, sizeof(r->error)) ||
            !memchr(r->version, 0, sizeof(r->version))) return false;
        if (*r->id && (!ryzobee_uuid(r->id) || !ryzobee_uuid(r->job) || r->ota > 1 || r->restart > 1 ||
            r->progress < 0 || r->progress > 100)) return false;
    }
    return true;
}

static void cloud_task(void *unused)
{
    (void)unused;
    esp_err_t err = load_identity();
    if (err != ESP_OK) {
        startup_failed("Identity unavailable; provision identity partition", err);
        vTaskDelete(NULL); return;
    }
    err = nvs_flash_init_partition("cloud_state");
    if (err == ESP_OK) err = nvs_open_from_partition("cloud_state", "ryzobee", NVS_READWRITE, &state_nvs);
    if (err != ESP_OK) { startup_failed("Task storage unavailable", err); vTaskDelete(NULL); return; }
    size_t size = sizeof(journal);
    err = nvs_get_blob(state_nvs, "tasks_v1", &journal, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) journal = (journal_t){.version = 1};
    else if (err != ESP_OK || size != sizeof(journal) || !valid_journal()) {
        startup_failed("Invalid task journal; refusing cloud commands", ESP_ERR_INVALID_STATE); vTaskDelete(NULL); return;
    }
    err = recover_tasks();
    if (err != ESP_OK) { startup_failed("Boot recovery failed", err); vTaskDelete(NULL); return; }
    int64_t saved_time = 0;
    if (nvs_get_i64(state_nvs, "time", &saved_time) == ESP_OK && saved_time > time(NULL)) {
        struct timeval tv = {.tv_sec = saved_time};
        settimeofday(&tv, NULL);
    }
    snprintf(boot_id, sizeof(boot_id), "%08" PRIx32 "%08" PRIx32, esp_random(), esp_random());
    ESP_LOGI(TAG, "Identity verified: device=%s MAC=%s version=%s", device_id, mac, esp_app_get_description()->version);
    ESP_LOGI(TAG, "Waiting for STA and NTP; OTA key installed=%d hardware=%s", !!ota_config.key_id[0], ota_config.hardware_version);
    while (true) {
#if MAKERHUB_WIFI_ENABLED
        if (makerhub_wifi_get_state() == MAKERHUB_WIFI_CONNECTED && makerhub_ntp_is_synced()) break;
#endif
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (verify_identity(true) != ESP_OK) { ESP_LOGE(TAG, "Certificate time/identity invalid"); vTaskDelete(NULL); return; }
    esp_mqtt_client_config_t config = {
        .broker.address.uri = "mqtts://mqtt.ryzobee.com:8883",
        .broker.verification.certificate = mqtt_ca,
        .credentials.client_id = credential_id,
        .credentials.authentication.certificate = chain,
        .credentials.authentication.key = private_key,
        .session.protocol_ver = MQTT_PROTOCOL_V_5,
        .session.keepalive = 30,
        .network.disable_auto_reconnect = true,
        .network.timeout_ms = 10000,
        .buffer.size = 4096,
        .buffer.out_size = 4096,
        .task.stack_size = 6144,
    };
    mqtt = esp_mqtt_client_init(&config);
    if (!mqtt || esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL) != ESP_OK ||
        esp_mqtt_client_start(mqtt) != ESP_OK) {
        ESP_LOGE(TAG, "MQTT start failed"); vTaskDelete(NULL); return;
    }
    unsigned observed_epoch = 0, retry_seconds = 1;
    int64_t next_retry = esp_timer_get_time()+15000000, next_state = 0, next_time_save = 0, next_report = 0;
    for (;;) {
        incoming_t message;
        if (xQueueReceive(inbox, &message, pdMS_TO_TICKS(200)) == pdTRUE) {
            handle_message(&message);
            free(message.json);
        }
        int64_t now = esp_timer_get_time();
        if (atomic_exchange(&disconnect_requested, false)) esp_mqtt_client_disconnect(mqtt);
        if (connected) {
            retry_seconds = 1;
            next_retry = now + 1000000;
        } else if (now >= next_retry) {
#if MAKERHUB_WIFI_ENABLED
            if (makerhub_wifi_get_state() == MAKERHUB_WIFI_CONNECTED) esp_mqtt_client_reconnect(mqtt);
#endif
            next_retry = now + (int64_t)retry_seconds*1000000 + esp_random()%1000000;
            if (retry_seconds < 60) retry_seconds = retry_seconds > 30 ? 60 : retry_seconds*2;
        }
        if (ready && observed_epoch != connection_epoch) {
            observed_epoch = connection_epoch;
            publish_state();
            next_state = now + 30000000;
            for (unsigned i = 0; i < JOURNAL_COUNT; ++i) if (*journal.records[i].id) report(&journal.records[i]);
        }
        if (ready && now >= next_state) { publish_state(); next_state = now + 30000000; }
        if (ready && now >= next_report) {
            for (unsigned i = 0; i < JOURNAL_COUNT; ++i) if (report_pending[i]) report(&journal.records[i]);
            next_report = now + 5000000;
        }
        if (now >= next_time_save && makerhub_ntp_is_synced()) {
            if (nvs_set_i64(state_nvs, "time", time(NULL)) == ESP_OK) nvs_commit(state_nvs);
            next_time_save = now + 3600000000LL;
        }
        if (waiting_ota) {
            if (time(NULL) >= waiting_deadline ||
                (refresh_attempts >= 3 && now >= refresh_at)) {
                transition(waiting_record, "failed", waiting_record->progress, "url_refresh_timeout");
                clear_waiting();
            } else if (ready && now >= refresh_at) refresh_url();
        }
    }
}

esp_err_t ryzobee_start(void)
{
    if (inbox) return ESP_ERR_INVALID_STATE;
    inbox = xQueueCreate(4, sizeof(incoming_t));
    if (!inbox) return ESP_ERR_NO_MEM;
    if (xTaskCreate(cloud_task, "ryzobee", 12288, NULL, 4, NULL) != pdPASS) {
        vQueueDelete(inbox); inbox = NULL; return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#ifdef RYZOBEE_SELFTEST
#include "../tests/ryzobee_component/control_plane.inc"
#endif
