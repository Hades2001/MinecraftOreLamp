/* Opt-in hardware test image only. Set a nonexistent SSID via UART, then
 * restore the saved credentials. Never linked into the normal firmware. */
#include <assert.h>
#include "makerhub.h"
static void policy_test(void *arg)
{
    while (makerhub_wifi_get_state()!=MAKERHUB_WIFI_FAILED) vTaskDelay(pdMS_TO_TICKS(50));
    assert(makerhub_wifi_get_failure_count()==2);
    assert(!wifi_is_connected() && !makerhub_wifi_is_softap());
    vTaskDelay(pdMS_TO_TICKS(5000));
    assert(makerhub_wifi_get_state()==MAKERHUB_WIFI_FAILED);
    assert(makerhub_wifi_get_failure_count()==2); // No infinite retries.
    ESP_LOGI("wifi_policy_test","PASS: two attempts, failed STA stable for 5 seconds, no SoftAP");
    makerhub_wifi_set_auto_softap(true);
    while (makerhub_wifi_get_state()!=MAKERHUB_WIFI_SOFTAP_READY) vTaskDelay(pdMS_TO_TICKS(50));
    assert(wifi_wait_connected(0) && makerhub_wifi_is_softap());
    char ip[16]; wifi_get_ip(ip,sizeof(ip));
    assert(strcmp(ip,"192.168.4.1")==0);
    ESP_LOGI("wifi_policy_test","PASS: enabling fallback at runtime starts SoftAP");
    vTaskDelete(NULL);
}
void __real_app_main(void);
void __wrap_app_main(void)
{
    assert(makerhub_wifi_get_auto_softap() && makerhub_wifi_get_max_failures()==3);
    assert(makerhub_wifi_set_max_failures(0)==ESP_ERR_INVALID_ARG);
    assert(makerhub_wifi_set_max_failures(256)==ESP_ERR_INVALID_ARG);
    assert(makerhub_wifi_get_max_failures()==3);
    assert(makerhub_wifi_set_max_failures(1)==ESP_OK);
    assert(makerhub_wifi_set_max_failures(255)==ESP_OK);
    assert(makerhub_wifi_set_max_failures(2)==ESP_OK);
    makerhub_wifi_set_auto_softap(false);
    assert(!makerhub_wifi_get_auto_softap());
    ESP_ERROR_CHECK(xTaskCreate(policy_test,"wifi_policy_test",3072,NULL,3,NULL)==pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    __real_app_main();
}
