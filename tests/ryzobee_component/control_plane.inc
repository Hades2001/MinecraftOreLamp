/* Compiled only into the opt-in test firmware, in ryzobee.c's private context.
 * Uses its own NVS namespace and never connects or publishes to the broker. */
#include <assert.h>

static incoming_t test_receive(const char *topic, const char *text, size_t length)
{
    esp_mqtt_event_t event = {.event_id=MQTT_EVENT_DATA, .total_data_len=length,
        .topic=(char *)topic, .topic_len=strlen(topic), .qos=1};
    for (size_t pos = 0; pos < length;) {
        size_t count = length-pos > 137 ? 137 : length-pos;
        event.data = (char *)text+pos;
        event.data_len = count;
        event.current_data_offset = pos;
        mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
        pos += count;
        event.topic = NULL;
        event.topic_len = 0;
    }
    incoming_t received;
    assert(xQueueReceive(inbox, &received, 0) == pdTRUE);
    assert(received.length == length && !memcmp(received.json, text, length));
    return received;
}

void ryzobee_control_plane_selftest(void)
{
    assert(!inbox && !ready && !mqtt);
    assert(load_identity() == ESP_OK);
    assert(nvs_flash_init_partition("cloud_state") == ESP_OK);
    assert(nvs_open_from_partition("cloud_state", "ryzobee_test", NVS_READWRITE, &state_nvs) == ESP_OK);
    assert(nvs_erase_all(state_nvs) == ESP_OK);
    assert(nvs_commit(state_nvs) == ESP_OK);
    journal = (journal_t){.version=1};
    inbox = xQueueCreate(4, sizeof(incoming_t));
    assert(inbox);
    char payload[1024];
    snprintf(payload, sizeof(payload), "{\"schema_version\":1,\"command_id\":\"11111111-1111-4111-8111-111111111111\","
        "\"job_id\":\"22222222-2222-4222-8222-222222222222\",\"device_id\":\"%s\","
        "\"type\":\"command\",\"expires_at\":\"2099-01-01T00:00:00Z\",\"data\":{\"action\":\"get_info\"}}", device_id);
    char *large = malloc(RYZOBEE_MAX_MESSAGE);
    assert(large);
    memset(large, ' ', RYZOBEE_MAX_MESSAGE);
    memcpy(large, payload, strlen(payload));
    incoming_t received = test_receive(commands_topic, large, RYZOBEE_MAX_MESSAGE);
    handle_message(&received);
    free(received.json);
    free(large);
    assert(!strcmp(journal.records[0].state, "succeeded"));
    assert(journal.next == 1);
    received = test_receive(commands_topic, payload, strlen(payload));
    handle_message(&received);
    assert(journal.next == 1); /* QoS duplicate reused the existing result. */
    free(received.json);
    journal_t saved = journal;
    memset(&journal, 0, sizeof(journal));
    size_t size = sizeof(journal);
    assert(nvs_get_blob(state_nvs, "tasks_v1", &journal, &size) == ESP_OK);
    assert(size == sizeof(journal) && !memcmp(&saved, &journal, size));
    received = test_receive(commands_topic, payload, strlen(payload));
    handle_message(&received);
    free(received.json);
    assert(journal.next == 1);
    /* Inconsistent fragment offsets, oversized payloads, retained messages and
     * foreign topics must never reach the worker. */
    esp_mqtt_event_t event = {.total_data_len=10, .data="{}", .data_len=2,
        .topic=commands_topic, .topic_len=strlen(commands_topic)};
    mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
    event.current_data_offset = 3;
    mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
    assert(!assembly.json && uxQueueMessagesWaiting(inbox) == 0);
    event.current_data_offset = 0;
    event.total_data_len = RYZOBEE_MAX_MESSAGE+1;
    mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
    assert(!assembly.json);
    event.total_data_len = 2;
    event.retain = true;
    mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
    assert(!assembly.json);
    event.retain = false;
    event.topic = "foreign/device/ota";
    event.topic_len = strlen(event.topic);
    mqtt_event(NULL, NULL, MQTT_EVENT_DATA, &event);
    assert(uxQueueMessagesWaiting(inbox) == 0);
    snprintf(payload, sizeof(payload), "{\"schema_version\":1,\"command_id\":\"33333333-3333-4333-8333-333333333333\","
        "\"job_id\":\"22222222-2222-4222-8222-222222222222\",\"device_id\":\"%s\","
        "\"type\":\"ota\",\"expires_at\":\"2099-01-01T00:00:00Z\","
        "\"data\":{\"protocol\":\"ryzobee-ota-v1\",\"simulated\":true}}", device_id);
    received = test_receive(ota_topic, payload, strlen(payload));
    handle_message(&received);
    free(received.json);
    assert(!strcmp(journal.records[1].state, "failed"));
    assert(!strcmp(journal.records[1].error, "simulated_not_allowed"));
    assert(nvs_erase_all(state_nvs) == ESP_OK);
    assert(nvs_commit(state_nvs) == ESP_OK);
    nvs_close(state_nvs);
    memset(&journal, 0, sizeof(journal));
    memset(report_pending, 0, sizeof(report_pending));
    vQueueDelete(inbox);
    inbox = NULL;
    cJSON_Delete(identity);
    identity = NULL;
    ESP_LOGI("ryzobee_test", "PASS: 65536-byte fragmentation, QoS duplicate, persisted replay, bad fragments, retain, topic isolation, OTA rejection");
}
