#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "driver/uart.h"
#include "driver/gpio.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "bridge_transport.h"
#include "wifi_credentials.h"
#include "bridge_config.h"
#include "v3_io.h"



#define TCP_PORT        3333

#define UART_PORT       UART_NUM_1
#define UART_TX_PIN     43
#define UART_RX_PIN     44
#define UART_BUF_SIZE   1024

#define LED_GPIO        GPIO_NUM_46

static const char *TAG = "UART_TCP_BRIDGE";

static EventGroupHandle_t wifi_event_group;
static const int WIFI_CONNECTED_BIT = BIT0;

static QueueHandle_t uart_events;

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    static bool associated_once;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *event = event_data;
        wifi_ap_record_t ap;
        char rssi[16] = "unavailable";

        /* Read the driver's current AP record without starting another scan.
         * The event still identifies the AP if the link dropped in the meantime. */
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
            memcmp(ap.bssid, event->bssid, sizeof(event->bssid)) == 0) {
            snprintf(rssi, sizeof(rssi), "%d dBm", (int)ap.rssi);
        }
        ESP_LOGI(TAG, "Wi-Fi %s bssid=" MACSTR " channel=%u rssi=%s",
                 associated_once ? "reconnected" : "connected",
                 MAC2STR(event->bssid), (unsigned)event->channel, rssi);
        associated_once = true;
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = event_data;
        int reason = event ? event->reason : 0;
        bridge_transport_wifi_lost(reason);
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected reason=%d, retrying...", reason);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    wifi_config_t wifi_config = {
        .sta = {
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .bssid_set = false,
            .channel = 0,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    if (!bridge_wifi_credentials(wifi_config.sta.ssid, wifi_config.sta.password)) {
        ESP_LOGW(TAG, "Wi-Fi disabled: no valid local credentials");
        return;
    }

    wifi_event_group = xEventGroupCreate();
    if (!wifi_event_group) {
        ESP_LOGE(TAG, "Could not allocate Wi-Fi event group");
        return;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    /* Keep client heartbeats from waiting for modem-sleep wakeups. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    wifi_ps_type_t power_save;
    ESP_ERROR_CHECK(esp_wifi_get_ps(&power_save));
    ESP_LOGI(TAG, "Wi-Fi power save=%d (WIFI_PS_NONE=%d)",
             (int)power_save, (int)WIFI_PS_NONE);

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to Wi-Fi...");
}

static void uart_init(void)
{
    uart_config_t uart_config = {
        .baud_rate = BRIDGE_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_XTAL,
    };

    ESP_ERROR_CHECK(uart_driver_install(UART_PORT, UART_BUF_SIZE * 2, 0, BRIDGE_UART_EVENTS, &uart_events, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(UART_PORT,
                                 UART_TX_PIN,
                                 UART_RX_PIN,
                                 UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));

    ESP_ERROR_CHECK(uart_set_rx_full_threshold(UART_PORT,64));
    ESP_ERROR_CHECK(uart_set_rx_timeout(UART_PORT,2));
    uint32_t actual_baud=0;
    ESP_ERROR_CHECK(uart_get_baudrate(UART_PORT,&actual_baud));
    ESP_LOGI(TAG,"UART1 8N1 XTAL40MHz requested=%u divider_readback=%" PRIu32 " TX=%d RX=%d",BRIDGE_UART_BAUD,actual_baud,UART_TX_PIN,UART_RX_PIN);
}

static void led_init(void)
{
    ESP_ERROR_CHECK(gpio_reset_pin(LED_GPIO));
    ESP_ERROR_CHECK(gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_level(LED_GPIO, 0));
    ESP_LOGI(TAG, "LED ready on GPIO %d", LED_GPIO);
}

void app_main(void)
{
#if BRIDGE_EPUCK_V3
    v3_io_start();
#endif
    esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS initialization failed (%s); Wi-Fi disabled", esp_err_to_name(ret));
        return;
    }

    led_init();
    uart_init();
    wifi_init_sta();

    if (wifi_event_group)
        bridge_transport_start(wifi_event_group, WIFI_CONNECTED_BIT, UART_PORT, LED_GPIO, uart_events);
}
