#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "Certs/cert.h"

/* ============================ User configuration ============================ */

#define WIFI_SSID           "your_ssid"
#define WIFI_PASSWORD       "password"

/* EU cloud: mqtt.eu.thingsboard.cloud */
#define TB_BROKER_URI       "mqtts://mqtt.thingsboard.cloud:8883"
#define TB_ACCESS_TOKEN     "your_token"

/* ============================== GPIO assignment ============================= */

#define DHT_GPIO            GPIO_NUM_4       // data (s) 
#define LAMP_GPIO           GPIO_NUM_32     /* relay module -> 220VAC lamp     */
#define FAN_GPIO            GPIO_NUM_27     /* relay        */
#define MOTOR_PWM_GPIO      GPIO_NUM_33     /* L298N ENB (speed, PWM)          */
#define MOTOR_IN4_GPIO      GPIO_NUM_26     /* L298N IN4     */
#define ENCODER_GPIO        GPIO_NUM_18     /* D0 PIN */

/* Most relay modules are active LOW: set to 0 in that case */
#define LAMP_ACTIVE_LEVEL   1
#define FAN_ACTIVE_LEVEL    1

/* ================================= Settings ================================= */

#define ENCODER_PPR         20              /* pulses per revolution           */

#define OFFLINE_STOP_MS     10000           /* stop motor after 10 s offline   */
#define OFFLINE_CHECK_MS    100

#define SAMPLE_PERIOD_MS    1000
#define PUBLISH_EVERY_N     5               /* publish every 5 seconds         */

/* ================================= Topics =================================== */

#define TOPIC_TELEMETRY     "v1/devices/me/telemetry"
#define TOPIC_RPC_REQUEST   "v1/devices/me/rpc/request/"
#define TOPIC_RPC_RESPONSE  "v1/devices/me/rpc/response/"

/* ================================= Globals ================================== */

static const char *TAG = "APP";

#define WIFI_CONNECTED_BIT  BIT0

static EventGroupHandle_t       s_wifi_events;
static esp_mqtt_client_handle_t s_mqtt;
static volatile bool            s_mqtt_connected;

static volatile bool s_lamp_on;
static volatile bool s_fan_on;
static volatile int  s_motor_speed;         /* 0..100 % */
static volatile bool s_wifi_up;
static SemaphoreHandle_t s_motor_lock;

static pcnt_unit_handle_t s_pcnt;

/* ================================ Actuators ================================= */

static void lamp_set(bool on)
{
    s_lamp_on = on;
    gpio_set_level(LAMP_GPIO, on ? LAMP_ACTIVE_LEVEL : !LAMP_ACTIVE_LEVEL);
}

static void fan_set(bool on)
{
    s_fan_on = on;
    gpio_set_level(FAN_GPIO, on ? FAN_ACTIVE_LEVEL : !FAN_ACTIVE_LEVEL);
}

/* Call only while holding s_motor_lock */
static void motor_apply(int percent)
{
    if (percent < 0)   percent = 0;
    if (percent > 100) percent = 100;
    s_motor_speed = percent;

    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (percent * 1023) / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* Ramp the duty in small steps: less inrush current and gentler on the gearbox */
#define MOTOR_RAMP_STEPS     8
#define MOTOR_RAMP_STEP_MS   25

/* Cuts power right away, without a ramp */
static void motor_stop_immediate(void)
{
    xSemaphoreTake(s_motor_lock, portMAX_DELAY);
    motor_apply(0);
    xSemaphoreGive(s_motor_lock);
    ESP_LOGI("MOTOR", "forced stop (immediate, no ramp)");
}

static void motor_set(int percent)
{
    xSemaphoreTake(s_motor_lock, portMAX_DELAY);
    int from = s_motor_speed;
    xSemaphoreGive(s_motor_lock);

    int to = percent;
    if (to < 0)   to = 0;
    if (to > 100) to = 100;

    for (int i = 1; i <= MOTOR_RAMP_STEPS && to != from; i++) {
        xSemaphoreTake(s_motor_lock, portMAX_DELAY);
        motor_apply(from + (to - from) * i / MOTOR_RAMP_STEPS);
        xSemaphoreGive(s_motor_lock);
        vTaskDelay(pdMS_TO_TICKS(MOTOR_RAMP_STEP_MS));
    }

    ESP_LOGI("MOTOR", "requested=%d%% applied=%d%% duty=%d/1023",
             percent, s_motor_speed, (s_motor_speed * 1023) / 100);
}

static void actuators_init(void)
{
    s_motor_lock = xSemaphoreCreateMutex();
    assert(s_motor_lock);

    gpio_reset_pin(LAMP_GPIO);
    gpio_reset_pin(FAN_GPIO);

    /* Write the OFF level before enabling the outputs */
    lamp_set(false);
    fan_set(false);
    gpio_set_direction(LAMP_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_direction(FAN_GPIO, GPIO_MODE_OUTPUT);

    const ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num       = LEDC_TIMER_0,
        .freq_hz         = 20000,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    const ledc_channel_config_t channel = {
        .gpio_num   = MOTOR_PWM_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = LEDC_CHANNEL_0,
        .timer_sel  = LEDC_TIMER_0,
        .duty       = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel));

    /* One direction only: IN3 = GND, IN4 = HIGH. ENB is still 0 here */
    gpio_reset_pin(MOTOR_IN4_GPIO);
    gpio_set_direction(MOTOR_IN4_GPIO, GPIO_MODE_INPUT_OUTPUT); /* readable */
    gpio_set_level(MOTOR_IN4_GPIO, 1);
}

/* ================================== DHT11 =================================== */

static portMUX_TYPE s_dht_lock = portMUX_INITIALIZER_UNLOCKED;

static void dht_init(void)
{
    gpio_reset_pin(DHT_GPIO);
    gpio_set_direction(DHT_GPIO, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_pull_mode(DHT_GPIO, GPIO_PULLUP_ONLY);
    gpio_set_level(DHT_GPIO, 1);
}

/* Time (us) the line stays at 'level', or -1 on timeout */
static int dht_wait(int level, int timeout_us)
{
    int64_t start = esp_timer_get_time();
    while (gpio_get_level(DHT_GPIO) == level) {
        if (esp_timer_get_time() - start > timeout_us) {
            return -1;
        }
    }
    return (int)(esp_timer_get_time() - start);
}

static esp_err_t dht_read(float *temperature, float *humidity)
{
    uint8_t data[5] = {0};
    esp_err_t err = ESP_OK;

    /* Start signal: LOW for at least 18 ms */
    gpio_set_level(DHT_GPIO, 0);
    esp_rom_delay_us(20000);

    /* The bit timing is critical: block interrupts (about 5 ms) */
    portENTER_CRITICAL(&s_dht_lock);
    gpio_set_level(DHT_GPIO, 1);            /* release the line */
    esp_rom_delay_us(5);

    /* Sensor response: wait HIGH, then LOW 80us, then HIGH 80us */
    if (dht_wait(1, 100) < 0 || dht_wait(0, 100) < 0 || dht_wait(1, 100) < 0) {
        err = ESP_ERR_TIMEOUT;
    }

    for (int i = 0; i < 40 && err == ESP_OK; i++) {
        int low  = dht_wait(0, 80);
        int high = (low < 0) ? -1 : dht_wait(1, 100);
        if (high < 0) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        data[i / 8] <<= 1;
        if (high > 45) {                    /* ~27us = 0, ~70us = 1 */
            data[i / 8] |= 1;
        }
    }
    portEXIT_CRITICAL(&s_dht_lock);

    if (err != ESP_OK) {
        return err;
    }
    if ((uint8_t)(data[0] + data[1] + data[2] + data[3]) != data[4]) {
        return ESP_ERR_INVALID_CRC;
    }

    *humidity    = data[0] + data[1] * 0.1f;
    *temperature = data[2] + (data[3] & 0x7F) * 0.1f;
    if (data[3] & 0x80) {
        *temperature = -*temperature;
    }
    return ESP_OK;
}

/* ================================= Encoder ================================== */

static void encoder_init(void)
{
    const pcnt_unit_config_t unit_cfg = {
        .high_limit = 32767,
        .low_limit  = -1,
    };
    ESP_ERROR_CHECK(pcnt_new_unit(&unit_cfg, &s_pcnt));

    const pcnt_glitch_filter_config_t filter = { .max_glitch_ns = 1000 };
    ESP_ERROR_CHECK(pcnt_unit_set_glitch_filter(s_pcnt, &filter));

    const pcnt_chan_config_t chan_cfg = {
        .edge_gpio_num  = ENCODER_GPIO,
        .level_gpio_num = -1,
    };
    pcnt_channel_handle_t chan;
    ESP_ERROR_CHECK(pcnt_new_channel(s_pcnt, &chan_cfg, &chan));
    ESP_ERROR_CHECK(gpio_set_pull_mode(ENCODER_GPIO, GPIO_PULLUP_ONLY));

    /* Count rising edges only */
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chan,
                    PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                    PCNT_CHANNEL_EDGE_ACTION_HOLD));

    ESP_ERROR_CHECK(pcnt_unit_enable(s_pcnt));
    ESP_ERROR_CHECK(pcnt_unit_clear_count(s_pcnt));
    ESP_ERROR_CHECK(pcnt_unit_start(s_pcnt));
}

/* RPM since the previous call */
static float encoder_read_rpm(void)
{
    static int64_t last_us;
    int pulses = 0;
    int64_t now = esp_timer_get_time();

    pcnt_unit_get_count(s_pcnt, &pulses);
    pcnt_unit_clear_count(s_pcnt);

    float minutes = (now - last_us) / 60000000.0f;
    last_us = now;
    return (pulses / (float)ENCODER_PPR) / minutes;
}

/* =================================== MQTT =================================== */

static void handle_rpc(esp_mqtt_event_handle_t event)
{
    const int prefix_len = strlen(TOPIC_RPC_REQUEST);

    if (event->topic_len <= prefix_len ||
        event->data_len != event->total_data_len ||     /* ignore fragments */
        strncmp(event->topic, TOPIC_RPC_REQUEST, prefix_len) != 0) {
        return;
    }

    ESP_LOGI(TAG, "RPC received: %.*s", event->data_len, event->data);

    cJSON *root = cJSON_ParseWithLength(event->data, event->data_len);
    const cJSON *method = cJSON_GetObjectItem(root, "method");
    const cJSON *params = cJSON_GetObjectItem(root, "params");

    if (!cJSON_IsString(method)) {
        cJSON_Delete(root);
        return;
    }

    const char *name = method->valuestring;
    char reply[16];

    if (strcmp(name, "setLamp") == 0 && cJSON_IsBool(params)) {
        lamp_set(cJSON_IsTrue(params));
    } else if (strcmp(name, "setFan") == 0 && cJSON_IsBool(params)) {
        fan_set(cJSON_IsTrue(params));
    } else if (strcmp(name, "setMotorSpeed") == 0 && cJSON_IsNumber(params)) {
        motor_set(params->valueint);
    }

    if (strstr(name, "Lamp")) {
        snprintf(reply, sizeof(reply), "%s", s_lamp_on ? "true" : "false");
    } else if (strstr(name, "Fan")) {
        snprintf(reply, sizeof(reply), "%s", s_fan_on ? "true" : "false");
    } else if (strstr(name, "MotorSpeed")) {
        snprintf(reply, sizeof(reply), "%d", s_motor_speed);
    } else {
        cJSON_Delete(root);
        return;
    }

    char topic[64];
    snprintf(topic, sizeof(topic), TOPIC_RPC_RESPONSE "%.*s",
             event->topic_len - prefix_len, event->topic + prefix_len);
    esp_mqtt_client_publish(event->client, topic, reply, 0, 1, 0);

    ESP_LOGI(TAG, "RPC %s -> %s", name, reply);
    cJSON_Delete(root);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to ThingsBoard");
        s_mqtt_connected = true;
        esp_mqtt_client_subscribe(event->client, TOPIC_RPC_REQUEST "+", 1);
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_connected = false;
        ESP_LOGW(TAG, "Disconnected from ThingsBoard");
        break;

    case MQTT_EVENT_DATA:
        handle_rpc(event);
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error");
        break;

    default:
        break;
    }
}

static void mqtt_start(void)
{
    const esp_mqtt_client_config_t cfg = {
        .broker.address.uri = TB_BROKER_URI,
        .broker.verification.certificate = ca_cert_pem,
        .credentials.username = TB_ACCESS_TOKEN,    /* no password needed */
        .session.keepalive = 15,                    /* detect a lost link */
    };

    s_mqtt = esp_mqtt_client_init(&cfg);
    if (s_mqtt == NULL) {
        ESP_LOGE(TAG, "MQTT init failed");
        return;
    }
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID,
                                                   mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_mqtt));
}

/* =================================== Wi-Fi ================================== */

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, reconnecting...");
        s_wifi_up = false;
        esp_wifi_connect();
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_up = true;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_handler, NULL));

    wifi_config_t wifi_cfg = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA_PSK,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
}

/* ================================== Tasks =================================== */

/* Stops the motor if the connection is lost */
static void offline_task(void *arg)
{
    int offline_ms = 0;
    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(OFFLINE_CHECK_MS));

        if (s_wifi_up && s_mqtt_connected) {
            offline_ms = 0;
        } else if (offline_ms < OFFLINE_STOP_MS) {
            offline_ms += OFFLINE_CHECK_MS;
        } else if (s_motor_speed > 0) {
            motor_stop_immediate();
            ESP_LOGW(TAG, "Offline: motor stopped");
        }
    }
}

static void telemetry_task(void *arg)
{
    float temperature = 0, humidity = 0;
    int cycle = 0;

    encoder_read_rpm();     /* reset the reference time and counter */
    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
        float rpm = encoder_read_rpm();

        ESP_LOGI("MOTOR", "speed=%d%% rpm=%.0f", s_motor_speed, rpm);

        if (++cycle < PUBLISH_EVERY_N) {
            continue;
        }
        cycle = 0;

        bool dht_ok = (dht_read(&temperature, &humidity) == ESP_OK);

        char json[256];
        int len = snprintf(json, sizeof(json),
                           "{\"rpm\":%.0f,\"lamp\":%s,\"fan\":%s,\"motorSpeed\":%d",
                           rpm,
                           s_lamp_on ? "true" : "false",
                           s_fan_on ? "true" : "false",
                           s_motor_speed);

        if (dht_ok) {
            len += snprintf(json + len, sizeof(json) - len,
                            ",\"temperature\":%.1f,\"humidity\":%.1f",
                            temperature, humidity);
        } else {
            ESP_LOGW(TAG, "DHT read failed");
        }
        snprintf(json + len, sizeof(json) - len, "}");

        ESP_LOGI(TAG, "%s", json);
        if (s_mqtt_connected) {
            esp_mqtt_client_publish(s_mqtt, TOPIC_TELEMETRY, json, 0, 1, 0);
        }
    }
}

/* =================================== Main =================================== */

void app_main(void)
{
    /* Put the outputs in a safe state first */
    actuators_init();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    dht_init();
    encoder_init();

    xTaskCreatePinnedToCore(offline_task, "offline", 4096, NULL, 10, NULL, 1);

    wifi_init_sta();
    xTaskCreatePinnedToCore(telemetry_task, "telemetry", 4096, NULL, 5, NULL, 1);

    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    mqtt_start();
}