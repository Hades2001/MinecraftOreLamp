#include "ore_tap.h"
#include "ore_tap_logic.h"
#include "rootmaker_utils.h"
#include "rootmaker_pin.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

/* ST AN5038 section 5.6.4, plus latched TAP_SRC polling (no MCU IRQ needed).
 * https://www.st.com/resource/en/application_note/an5038-lis2dw12-alwayson-3axis-accelerometer-stmicroelectronics.pdf
 */
static const char *TAG="ore_tap";
enum {
    TAP_SHOCK=3, // 3 * 8 / 400 Hz = 60 ms
};
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t dev;
static uint8_t address;
static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static ore_tap_state_t state={.sensitivity=ORE_TAP_DEFAULT_SENSITIVITY,.debounce_ms=ORE_TAP_DEFAULT_DEBOUNCE_MS};
static SemaphoreHandle_t config_mutex;
static bool setting_saved;
static void (*callback)(void);
static TaskHandle_t task;
static esp_err_t read_reg(uint8_t reg,void *data,size_t len)
{
    return i2c_master_transmit_receive(dev,&reg,1,data,len,100);
}
static esp_err_t write_reg(uint8_t reg,uint8_t value)
{
    uint8_t data[]={reg,value};
    return i2c_master_transmit(dev,data,sizeof(data),100);
}
static void release_device(void)
{
    if(dev){i2c_master_bus_rm_device(dev);dev=NULL;}
    if(address){rootmaker_release_i2c_address(bus,address);address=0;}
}
static esp_err_t configure(uint8_t sensitivity)
{
    if(!bus){
        esp_err_t err=rootmaker_new_i2c_bus(&rootmaker_sys_i2c_port,&bus);
        if(err!=ESP_OK)return err;
    }
    release_device();
    uint8_t who=0;
    for(uint8_t addr=0x18;addr<=0x19;addr++){
        if(rootmaker_claim_i2c_address(bus,addr)!=ESP_OK)continue;
        address=addr;
        // An unused alternate address is normal; probe without NACK error logs.
        if(i2c_master_probe(bus,addr,100)!=ESP_OK){release_device();continue;}
        i2c_device_config_t cfg={.dev_addr_length=I2C_ADDR_BIT_LEN_7,.device_address=addr,.scl_speed_hz=100000};
        if(i2c_master_bus_add_device(bus,&cfg,&dev)==ESP_OK && read_reg(0x0f,&who,1)==ESP_OK && who==0x44)break;
        release_device();
    }
    if(!dev)return ESP_ERR_NOT_FOUND;
    esp_err_t err=write_reg(0x21,0x40); // software reset
    if(err!=ESP_OK)return err;
    uint8_t reset=0x40;
    for(unsigned i=0;i<20 && (reset&0x40);i++){
        vTaskDelay(pdMS_TO_TICKS(5));
        err=read_reg(0x21,&reset,1);if(err!=ESP_OK)return err;
    }
    if(reset&0x40)return ESP_ERR_TIMEOUT;
    uint8_t threshold=ore_tap_threshold(sensitivity);
    const uint8_t config[][2]={
        {0x21,0x0c}, // BDU and register auto-increment
        {0x25,0x04}, // +/-2 g, low noise
        {0x30,threshold},{0x31,0xe0|threshold},{0x32,0xe0|threshold}, // XYZ, priority Z/Y/X
        {0x33,0x04|TAP_SHOCK}, // shock 60 ms, quiet 10 ms at 400 Hz
        {0x34,0x00}, // single tap only
        {0x22,0x10}, // latch until TAP_SRC read
        {0x23,0x40}, // route single tap to INT1: required for latch to work
        {0x3f,0x20}, // enable embedded interrupts
        {0x20,0x74}, // 400 Hz, high performance (start after configuring)
    };
    for(unsigned i=0;i<sizeof(config)/sizeof(config[0]);i++){
        uint8_t value=0;
        err=write_reg(config[i][0],config[i][1]);if(err!=ESP_OK)return err;
        err=read_reg(config[i][0],&value,1);if(err!=ESP_OK)return err;
        if(value!=config[i][1])return ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t source=0;err=read_reg(0x39,&source,1);if(err!=ESP_OK)return err;
    portENTER_CRITICAL(&lock);
    state.ready=true;state.address=address;state.who_am_i=who;
    state.applied_sensitivity=sensitivity;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG,"LIS2DW12 ready: SDA=%d SCL=%d address=0x%02x WHO=0x%02x; sensitivity=%u threshold=%.1f mg, shock=%u ms",
             BOARD_SDA,BOARD_SCL,address,who,sensitivity,threshold*62.5,TAP_SHOCK*20);
    return ESP_OK;
}
static void tap_task(void *arg)
{
    (void)arg;bool online=false;unsigned failures=0,attempts=0;
    ore_tap_gate_t gate={0};unsigned sample_tick=0;
    for(;;){
        ore_tap_state_t current;ore_tap_get(&current);
        if(current.sensitivity!=current.applied_sensitivity)online=false;
        if(!online){
            portENTER_CRITICAL(&lock);state.ready=false;state.applied_sensitivity=0;portEXIT_CRITICAL(&lock);
            esp_err_t err=configure(current.sensitivity);
            if(err!=ESP_OK){
                release_device();
                portENTER_CRITICAL(&lock);state.errors++;portEXIT_CRITICAL(&lock);
                if(attempts++%10==0)ESP_LOGW(TAG,"LIS2DW12 unavailable (%s), retrying",esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(2000));continue;
            }
            online=true;failures=0;gate=(ore_tap_gate_t){.settle_until_ms=esp_timer_get_time()/1000+500};
        }
        uint8_t source=0;int16_t raw[3]={0};
        esp_err_t err=read_reg(0x39,&source,1);
        bool sample=(++sample_tick%5)==0;
        uint8_t data[6];
        if(err==ESP_OK && sample){
            err=read_reg(0x28,data,sizeof(data));
            if(err==ESP_OK)for(unsigned i=0;i<3;i++)raw[i]=(int16_t)((uint16_t)data[2*i]|((uint16_t)data[2*i+1]<<8));
        }
        bool accepted=false;
        portENTER_CRITICAL(&lock);
        if(err==ESP_OK){
            failures=0;state.polls++;
            if(sample){state.x_mg=(int32_t)raw[0]*1000/16384;state.y_mg=(int32_t)raw[1]*1000/16384;state.z_mg=(int32_t)raw[2]*1000/16384;}
            if(source&0x40){state.last_source=source;state.events++;}
            accepted=ore_accept_tap(source,esp_timer_get_time()/1000,state.debounce_ms,&gate);
            if(accepted)state.accepted++;
        }else{
            state.errors++;
            if(++failures>=5){state.ready=false;online=false;}
        }
        portEXIT_CRITICAL(&lock);
        if(accepted){ESP_LOGI(TAG,"Single tap: source=0x%02x",source);callback();}
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
esp_err_t ore_tap_start(void (*on_tap)(void))
{
    if(!on_tap)return ESP_ERR_INVALID_ARG;
    if(task)return ESP_ERR_INVALID_STATE;
    if(!config_mutex)config_mutex=xSemaphoreCreateMutex();
    if(!config_mutex)return ESP_ERR_NO_MEM;
    nvs_handle_t handle;uint32_t packed=0;
    esp_err_t err=nvs_open("ore_lamp",NVS_READONLY,&handle);
    if(err==ESP_OK){
        err=nvs_get_u32(handle,"tap_cfg_v1",&packed);
        if(err==ESP_OK){
            unsigned level=packed>>16;uint16_t ms=packed&0xffff;
            if(level>=1 && level<=ORE_TAP_MAX_SENSITIVITY && ore_tap_valid_debounce(ms)){
                state.sensitivity=level;state.debounce_ms=ms;setting_saved=true;
            }else err=ESP_ERR_INVALID_ARG;
        }else if(err==ESP_ERR_NVS_NOT_FOUND){
            // Upgrade older firmware without losing the user's saved sensitivity.
            uint8_t legacy=0;err=nvs_get_u8(handle,"tap_sens",&legacy);
            if(err==ESP_OK && ore_tap_threshold(legacy))state.sensitivity=legacy;
            else if(err==ESP_OK)err=ESP_ERR_INVALID_ARG;
        }
        nvs_close(handle);
    }
    if(err!=ESP_OK && err!=ESP_ERR_NVS_NOT_FOUND)
        ESP_LOGW(TAG,"Invalid/unreadable saved tap settings, using defaults");
    callback=on_tap;
    return xTaskCreate(tap_task,"ore_tap",4096,NULL,3,&task)==pdPASS?ESP_OK:ESP_ERR_NO_MEM;
}
void ore_tap_get(ore_tap_state_t *out)
{
    portENTER_CRITICAL(&lock);*out=state;portEXIT_CRITICAL(&lock);
}
esp_err_t ore_tap_set_config(uint8_t sensitivity,uint16_t debounce_ms)
{
    if((!sensitivity && !debounce_ms) || (sensitivity && !ore_tap_threshold(sensitivity)) ||
       (debounce_ms && !ore_tap_valid_debounce(debounce_ms)))return ESP_ERR_INVALID_ARG;
    if(!config_mutex)return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(config_mutex,portMAX_DELAY);
    ore_tap_state_t current;ore_tap_get(&current);
    esp_err_t err=ESP_OK;
    if(!sensitivity)sensitivity=current.sensitivity;
    if(!debounce_ms)debounce_ms=current.debounce_ms;
    if(!setting_saved || current.sensitivity!=sensitivity || current.debounce_ms!=debounce_ms){
        nvs_handle_t handle;
        err=nvs_open("ore_lamp",NVS_READWRITE,&handle);
        if(err==ESP_OK){
            // One NVS scalar keeps the pair consistent across interrupted writes.
            err=nvs_set_u32(handle,"tap_cfg_v1",((uint32_t)sensitivity<<16)|debounce_ms);
            if(err==ESP_OK)err=nvs_commit(handle);
            nvs_close(handle);
        }
        if(err==ESP_OK){
            setting_saved=true;
            portENTER_CRITICAL(&lock);state.sensitivity=sensitivity;state.debounce_ms=debounce_ms;portEXIT_CRITICAL(&lock);
        }
    }
    xSemaphoreGive(config_mutex);
    return err;
}
