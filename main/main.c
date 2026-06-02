#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <math.h>
#include "soc/rtc_cntl_reg.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_adc/adc_oneshot.h"

#define WIFI_SSID "IZZI-083C"
#define WIFI_PASSWORD "XW51SEQPGU5F1"

#define AIO_USERNAME "krp10"
#define AIO_KEY "aio_ACbp51Qt3tKuMOAOChcVwdzTmBvn"

#define AIO_BASE "http://io.adafruit.com/api/v2/" AIO_USERNAME "/feeds"
#define URL_NIVEL_PUBLISH AIO_BASE "/nivel-alcohol/data"
#define URL_ESTADO_PUBLISH AIO_BASE "/estado-alcohol/data"

#define PUBLISH_INTERVAL_MS 10000
#define HTTP_TIMEOUT_MS 8000
#define WIFI_MAX_RETRIES 5
#define MQ3_ADC_UNIT ADC_UNIT_1
#define MQ3_ADC_CHANNEL ADC_CHANNEL_6
#define MQ3_ADC_ATTEN ADC_ATTEN_DB_12
#define LED_VERDE GPIO_NUM_26
#define LED_AMARILLO GPIO_NUM_33
#define LED_ROJO GPIO_NUM_27
#define BUZZER GPIO_NUM_25
#define SDA 21
#define SCL 22
#define OLED_ADDR 0x3C

static const char *TAG = "ALCOHOL_HTTP";

#define RESP_BUF_SIZE 512

static char s_resp_buf[RESP_BUF_SIZE];
static int s_resp_len = 0;

static EventGroupHandle_t s_wifi_eg;

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

static int s_retry = 0;

static adc_oneshot_unit_handle_t s_adc;

static void i2c_init(void)
{
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = SDA,
        .scl_io_num = SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000};

    i2c_param_config(I2C_NUM_0, &conf);

    i2c_driver_install(
        I2C_NUM_0,
        conf.mode,
        0,
        0,
        0);
}

static void oled_cmd(uint8_t cmd)
{
    uint8_t data[2] = {0x00, cmd};

    i2c_master_write_to_device(
        I2C_NUM_0,
        OLED_ADDR,
        data,
        2,
        1000 / portTICK_PERIOD_MS);
}

static void oled_data(uint8_t data_byte)
{
    uint8_t data[2] = {0x40, data_byte};

    i2c_master_write_to_device(
        I2C_NUM_0,
        OLED_ADDR,
        data,
        2,
        1000 / portTICK_PERIOD_MS);
}

static void oled_init(void)
{
    vTaskDelay(pdMS_TO_TICKS(100));

    oled_cmd(0xAE);

    oled_cmd(0x20);
    oled_cmd(0x00);

    oled_cmd(0xB0);
    oled_cmd(0xC8);

    oled_cmd(0x00);
    oled_cmd(0x10);

    oled_cmd(0x40);

    oled_cmd(0x81);
    oled_cmd(0x7F);

    oled_cmd(0xA1);
    oled_cmd(0xA6);

    oled_cmd(0xA8);
    oled_cmd(0x3F);

    oled_cmd(0xA4);

    oled_cmd(0xD3);
    oled_cmd(0x00);

    oled_cmd(0xD5);
    oled_cmd(0x80);

    oled_cmd(0xD9);
    oled_cmd(0xF1);

    oled_cmd(0xDA);
    oled_cmd(0x12);

    oled_cmd(0xDB);
    oled_cmd(0x40);

    oled_cmd(0x8D);
    oled_cmd(0x14);

    oled_cmd(0xAF);
}

static void oled_clear(void)
{
    for (int page = 0; page < 8; page++)
    {
        oled_cmd(0xB0 + page);
        oled_cmd(0x00);
        oled_cmd(0x10);

        for (int i = 0; i < 128; i++)
        {
            oled_data(0x00);
        }
    }
}

static void oled_text(const char *text)
{
    oled_cmd(0xB0);

    oled_cmd(0x00);
    oled_cmd(0x10);

    while (*text)
    {
        for (int i = 0; i < 5; i++)
        {
            oled_data(0x7E);
        }

        oled_data(0x00);

        text++;
    }
}

static void hw_init(void)
{
    adc_oneshot_unit_init_cfg_t adc_cfg = {
        .unit_id = MQ3_ADC_UNIT,
        .clk_src = ADC_RTC_CLK_SRC_DEFAULT,
    };

    ESP_ERROR_CHECK(
        adc_oneshot_new_unit(
            &adc_cfg,
            &s_adc));

    adc_oneshot_chan_cfg_t ch_cfg = {
        .bitwidth = ADC_BITWIDTH_12,
        .atten = MQ3_ADC_ATTEN,
    };

    ESP_ERROR_CHECK(
        adc_oneshot_config_channel(
            s_adc,
            MQ3_ADC_CHANNEL,
            &ch_cfg));

    gpio_reset_pin(LED_VERDE);
    gpio_set_direction(LED_VERDE, GPIO_MODE_OUTPUT);

    gpio_reset_pin(LED_AMARILLO);
    gpio_set_direction(LED_AMARILLO, GPIO_MODE_OUTPUT);

    gpio_reset_pin(LED_ROJO);
    gpio_set_direction(LED_ROJO, GPIO_MODE_OUTPUT);

    gpio_reset_pin(BUZZER);
    gpio_set_direction(BUZZER, GPIO_MODE_OUTPUT);
}


static void wifi_event_handler(
    void *arg,
    esp_event_base_t base,
    int32_t id,
    void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }
    else if (base == WIFI_EVENT &&
             id == WIFI_EVENT_STA_DISCONNECTED)
    {
        if (s_retry < WIFI_MAX_RETRIES)
        {
            esp_wifi_connect();

            s_retry++;

            ESP_LOGW(
                TAG,
                "Reintentando WiFi %d/%d",
                s_retry,
                WIFI_MAX_RETRIES);
        }
        else
        {
            xEventGroupSetBits(
                s_wifi_eg,
                WIFI_FAIL_BIT);
        }
    }
    else if (base == IP_EVENT &&
             id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *ev =
            (ip_event_got_ip_t *)data;

        ESP_LOGI(
            TAG,
            "IP: " IPSTR,
            IP2STR(&ev->ip_info.ip));

        s_retry = 0;

        xEventGroupSetBits(
            s_wifi_eg,
            WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_eg = xEventGroupCreate();

    esp_netif_init();

    esp_event_loop_create_default();

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg =
        WIFI_INIT_CONFIG_DEFAULT();

    esp_wifi_init(&cfg);

    esp_event_handler_instance_t h1, h2;

    esp_event_handler_instance_register(
        WIFI_EVENT,
        ESP_EVENT_ANY_ID,
        &wifi_event_handler,
        NULL,
        &h1);

    esp_event_handler_instance_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        &wifi_event_handler,
        NULL,
        &h2);

    wifi_config_t wifi_cfg = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
        },
    };

    esp_wifi_set_mode(WIFI_MODE_STA);

    esp_wifi_set_config(
        WIFI_IF_STA,
        &wifi_cfg);

    esp_wifi_start();

    xEventGroupWaitBits(
        s_wifi_eg,
        WIFI_CONNECTED_BIT,
        pdFALSE,
        pdFALSE,
        portMAX_DELAY);

    ESP_LOGI(TAG, "WiFi conectado");
}

static esp_err_t http_event_handler(
    esp_http_client_event_t *evt)
{
    switch (evt->event_id)
    {
    case HTTP_EVENT_ERROR:
        ESP_LOGE(TAG, "HTTP ERROR");
        break;

    default:
        break;
    }

    return ESP_OK;
}

static esp_err_t aio_publish(
    const char *url,
    const char *value)
{
    char body[128];

    snprintf(
        body,
        sizeof(body),
        "{\"value\":\"%s\"}",
        value);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .transport_type = HTTP_TRANSPORT_OVER_TCP,
        .skip_cert_common_name_check = true,
    };

    esp_http_client_handle_t client =
        esp_http_client_init(&cfg);

    esp_http_client_set_header(
        client,
        "Content-Type",
        "application/json");

    esp_http_client_set_header(
        client,
        "X-AIO-Key",
        AIO_KEY);

    esp_http_client_set_post_field(
        client,
        body,
        strlen(body));

    esp_err_t err =
        esp_http_client_perform(client);

    esp_http_client_cleanup(client);

    return err;
}

static void task_cloud(void *pvParam)
{
    while (1)
    {
        int raw = 0;

        adc_oneshot_read(
            s_adc,
            MQ3_ADC_CHANNEL,
            &raw);

        // ADC - Voltaje
        float voltaje = ((float)raw / 4095.0) * 3.3;

        // Resistencia de carga usada en módulo MQ3
        float RL = 5.0;

        // Evitar división por cero
        if (voltaje <= 0.01)
        {
            voltaje = 0.01;
        }

        // Calcular Rs
        float Rs = ((3.3 - voltaje) / voltaje) * RL;

        // Calibracion de Ro
        float Ro = 47.5;

        // Relación Rs/Ro
        float ratio = Rs / Ro;

        // Curva aproximada del datasheet MQ3
        float alcohol_mgL = 0.08 * powf(ratio, -1.2);

        // Limitar rango
        if (alcohol_mgL < 0)
            alcohol_mgL = 0;

        if (alcohol_mgL > 10)
            alcohol_mgL = 10;

        // Convertir a porcentaje visual
        int porcentaje = (int)((alcohol_mgL / 10.0) * 100.0);

        ESP_LOGI(TAG,
                 "RAW=%d | Volt=%.2fV | Rs=%.2f | Ratio=%.2f | Alcohol=%.2f mg/L | %d%%",
                 raw,
                 voltaje,
                 Rs,
                 ratio,
                 alcohol_mgL,
                 porcentaje);

        gpio_set_level(LED_VERDE, 0);
        gpio_set_level(LED_AMARILLO, 0);
        gpio_set_level(LED_ROJO, 0);
        gpio_set_level(BUZZER, 0);

        char estado[20];

        if (porcentaje <= 29)
        {
            gpio_set_level(LED_VERDE, 1);

            strcpy(estado, "Seguro");
        }
        else if (porcentaje <= 59)
        {
            gpio_set_level(LED_AMARILLO, 1);

            strcpy(estado, "Precaucion");
        }
        else
        {
            gpio_set_level(LED_ROJO, 1);

            gpio_set_level(BUZZER, 1);

            strcpy(estado, "Alerta");
        }

        oled_clear();

        oled_text(estado);

        printf("OLED: %s\n", estado);

        char nivel_str[20];

        sprintf(
            nivel_str,
            "%d",
            porcentaje);

        aio_publish(
            URL_NIVEL_PUBLISH,
            nivel_str);

        aio_publish(
            URL_ESTADO_PUBLISH,
            estado);

        vTaskDelay(
            pdMS_TO_TICKS(
                PUBLISH_INTERVAL_MS));
    }
}

void app_main(void)
{
    WRITE_PERI_REG(
        RTC_CNTL_BROWN_OUT_REG,
        0);

    ESP_LOGI(
        TAG,
        "Sistema iniciado");

    esp_err_t ret =
        nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        nvs_flash_erase();

        nvs_flash_init();
    }

    hw_init();

    i2c_init();

    oled_init();

    oled_clear();

    oled_text("HELLO");

    wifi_init_sta();

    xTaskCreate(
        task_cloud,
        "cloud",
        8192,
        NULL,
        5,
        NULL);
}