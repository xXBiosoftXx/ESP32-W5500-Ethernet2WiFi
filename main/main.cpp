#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_eth.h"
#include "esp_eth_driver.h"
#include "esp_check.h"
#include "esp_mac.h"

#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"

#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esp_private/wifi.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"

static const char *TAG = "MAIN";
static esp_eth_handle_t s_eth_handle = NULL;
static QueueHandle_t flow_control_queue = NULL;
static bool s_sta_is_connected = false;
static bool s_ethernet_is_connected = false;
static uint8_t s_eth_mac[6];
static bool gpio_isr_svc_init_by_eth = false;

static esp_eth_netif_glue_handle_t eth_glue = NULL;
static esp_netif_t *eth_netif = NULL;

static esp_eth_mac_t *eth_mac = NULL;
static esp_eth_phy_t *eth_phy = NULL;


#define FLOW_CONTROL_QUEUE_TIMEOUT_MS (100)
#define FLOW_CONTROL_QUEUE_LENGTH (40)
#define FLOW_CONTROL_WIFI_SEND_TIMEOUT_MS (100)

#define SPI_ETH_CS      5
#define SPI_ETH_MOSI    23
#define SPI_ETH_MISO    19
#define SPI_ETH_CLK     18
#define SPI_ETH_RST     17
#define SPI_ETH_INT     16

#define WIFI_SSID       "ESP Eth2Wi-Fi Test"
#define WIFI_PSWD       ""

typedef struct {
    void *packet;
    uint16_t length;
} flow_control_msg_t;

// Forward packets from Wi-Fi to Ethernet
static esp_err_t pkt_wifi2eth(void *buffer, uint16_t len, void *eb){
    if(s_ethernet_is_connected){
        if(esp_eth_transmit(s_eth_handle, buffer, len) != ESP_OK){
            ESP_LOGE(TAG, "Ethernet send packet failed");
        }
    }
    esp_wifi_internal_free_rx_buffer(eb);
    return ESP_OK;
}

// Forward packets from Ethernet to Wi-Fi
// Note that, Ethernet works faster than Wi-Fi on ESP32
// so we need to add an extra queue to balace their speed difference
static esp_err_t pkt_eth2wifi(esp_eth_handle_t eth_handle, uint8_t *buffer, uint32_t len, void *priv){
    esp_err_t ret = ESP_OK;
    flow_control_msg_t msg = {
        .packet = buffer,
        .length = (uint16_t)len
    };
    
    if(xQueueSend(flow_control_queue, &msg, pdMS_TO_TICKS(FLOW_CONTROL_QUEUE_TIMEOUT_MS)) != pdTRUE){
        ESP_LOGE(TAG, "send flow control message failed or timeout");
        free(buffer);
        ret = ESP_FAIL;
    }
    return ret;
}

// This task will fetch the packet from the queue, and then send out through Wi-Fi.
// Wi-Fi handles packets slower than Ethernet, we might add some delay between each transmitting.
static void eth2wifi_flow_control_task(void *arg){
    flow_control_msg_t msg;
    int res = 0;
    uint32_t timeout = 0;
    while(1){
        if(xQueueReceive(flow_control_queue, &msg, pdMS_TO_TICKS(FLOW_CONTROL_QUEUE_TIMEOUT_MS)) == pdTRUE){
            timeout = 0;
            if(s_sta_is_connected && msg.length){
                do {
                    vTaskDelay(pdMS_TO_TICKS(timeout));
                    timeout += 2;
                    res = esp_wifi_internal_tx(WIFI_IF_AP, msg.packet, msg.length);
                } while(res && timeout < FLOW_CONTROL_WIFI_SEND_TIMEOUT_MS);

                if(res != ESP_OK){
                    ESP_LOGE(TAG, "WiFi send packet failed: %d", res);
                }
            }
            free(msg.packet);
        }
    }
    vTaskDelete(NULL);
}

// Event handler for Ethernet
static void eth_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data){
    
    switch(event_id){
        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Ethernet Link Up");
            s_ethernet_is_connected = true;
            esp_eth_ioctl(s_eth_handle, ETH_CMD_G_MAC_ADDR, s_eth_mac);
            esp_wifi_set_mac(WIFI_IF_AP, s_eth_mac);
            ESP_ERROR_CHECK(esp_wifi_start());
            break;

        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "Ethernet Link Down");
            s_ethernet_is_connected = false;
            ESP_ERROR_CHECK(esp_wifi_stop());
            break;

        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Ethernet Started");
            break;
        
        case ETHERNET_EVENT_STOP:
            ESP_LOGI(TAG, "Ethernet Stopped");
            break;

        default:
            break;
    }
}

// Event handler for Wi-Fi
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data){
    static uint8_t s_con_cnt = 0;
    switch(event_id){
        case WIFI_EVENT_AP_STACONNECTED:
            ESP_LOGI(TAG, "Wi-Fi AP got a station connected");
            if(!s_con_cnt){
                s_sta_is_connected = true;
                esp_wifi_internal_reg_rxcb(WIFI_IF_AP, pkt_wifi2eth);
            }
            s_con_cnt++;
            break;
        
        case WIFI_EVENT_AP_STADISCONNECTED:
            ESP_LOGI(TAG, "Wi-Fi AP got a station disconnected");
            s_con_cnt--;
            if(!s_con_cnt){
                s_sta_is_connected = false;
                esp_wifi_internal_reg_rxcb(WIFI_IF_AP, NULL);
            }
            break;

        default:
            break;
    }
}

static esp_err_t initialize_spi_bus(void){
    esp_err_t ret = ESP_OK;

    // 1. Install GPIO ISR Service
    ret = gpio_install_isr_service(0);

    if(ret == ESP_OK){
        gpio_isr_svc_init_by_eth = true;
    }
    else if(ret == ESP_ERR_INVALID_STATE){
       ESP_LOGW(TAG, "GPIO ISR handler has been already installed");
       ret = ESP_OK;
    }
    else{
        ESP_LOGE(TAG, "GPIO ISR handler install failed");
        return ret;
    }

    //2. Configure SPI Bus
    spi_bus_config_t buscfg ={};

    buscfg.mosi_io_num = SPI_ETH_MOSI;
    buscfg.miso_io_num = SPI_ETH_MISO;
    buscfg.sclk_io_num = SPI_ETH_CLK;
    
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;

    buscfg.max_transfer_sz = 4096;
    buscfg.intr_flags = 0;

    //3. Initialize SPI Bus
    ret = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);

    if(ret != ESP_OK){
        ESP_LOGE(TAG, "SPI host initialization failed: %s", esp_err_to_name(ret));
        return ret;
    }

    return ESP_OK;
}

void w5500_reset_chip(){
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << SPI_ETH_RST,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };

    gpio_config(&io);
    gpio_set_level((gpio_num_t)SPI_ETH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level((gpio_num_t)SPI_ETH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(500));
}

static esp_err_t initialize_ethernet(void){
    esp_err_t ret;

    //1. Reset W5500
    w5500_reset_chip();

    //2. Initialize SPI Bus
    ESP_RETURN_ON_ERROR(initialize_spi_bus(), TAG, "SPI initialize failed");

    //3. MAC Configuration
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    mac_config.rx_task_stack_size = 4096;

    //4. PHY Configuration
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = -1;

    //5. SPI Device Configuration
    spi_device_interface_config_t spi_devcfg = {};

    spi_devcfg.mode = 0;
    spi_devcfg.clock_speed_hz = 20 * 1000 * 1000;
    spi_devcfg.spics_io_num = SPI_ETH_CS;
    spi_devcfg.queue_size = 20;

    //6. w5500 Configuration
    eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &spi_devcfg);
    w5500_config.base.int_gpio_num = SPI_ETH_INT;

    //7. Create MAC
    eth_mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);

    if(eth_mac == NULL) {
        ESP_LOGE(TAG, "W5500 MAC Creation failed");
        return ESP_FAIL;
    }

    //8. Create PHY
    eth_phy = esp_eth_phy_new_w5500(&phy_config);

    if(eth_phy == NULL){
        ESP_LOGE(TAG, "W5500 PHY createion failed");
        return ESP_FAIL;
    }

    //9. Install Ethernet Driver
    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(eth_mac, eth_phy);

    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&eth_config, &s_eth_handle),
                        TAG,
                        "Ethernet driver installation failed"
    );

    //9.1 Set MAC Address (the W5500 driver does not provide one, it stays 00:00:00:00:00:00)
    uint8_t w5500_mac[6] = {};

    ESP_RETURN_ON_ERROR(esp_read_mac(w5500_mac, ESP_MAC_ETH), TAG, "Read Ethernet MAC failed");
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(s_eth_handle, ETH_CMD_S_MAC_ADDR, w5500_mac),
                        TAG,
                        "Set W5500 MAC address failed"
    );

    //10. Set Ethernet Input Path
    ESP_RETURN_ON_ERROR(esp_eth_update_input_path(s_eth_handle, pkt_eth2wifi, NULL),
                        TAG,
                        "Ethernet input path configuration failed"
    );

    //11. Enable Promiscuous Mode
    bool eth_promiscuous = true;

    ESP_RETURN_ON_ERROR(esp_eth_ioctl(s_eth_handle, ETH_CMD_S_PROMISCUOUS, &eth_promiscuous),
                        TAG,
                        "Enable promiscuous mode failed"
    );

    //12. register Event Handler
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL),
                        TAG,
                        "Ethernet event registration failed"
    );

    //13. Start Ethernet
    ESP_RETURN_ON_ERROR(esp_eth_start(s_eth_handle),
                        TAG,
                        "Ethernet start failed"
    );

    ESP_LOGI(TAG, "W5500 Ethernet initialized");

    return ESP_OK;
}

static void initialize_wifi(void){
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    
    wifi_config_t wifi_config = {};

    wifi_config.ap.ssid_len = strlen(WIFI_SSID);
    memcpy(wifi_config.ap.ssid, WIFI_SSID, strlen(WIFI_SSID));

    wifi_config.ap.max_connection = 4;
    wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    wifi_config.ap.channel = 1;
    
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));

}

static esp_err_t initialize_flow_control(void){
    flow_control_queue = xQueueCreate(FLOW_CONTROL_QUEUE_LENGTH, sizeof(flow_control_msg_t));
    if(!flow_control_queue){
        ESP_LOGE(TAG, "Create flow control queue failed");
        return ESP_FAIL;
    }

    BaseType_t ret = xTaskCreate(eth2wifi_flow_control_task, "flow_ctl", 2048, NULL, (tskIDLE_PRIORITY + 2), NULL);
    if(ret != pdTRUE){
        ESP_LOGE(TAG, "Create flow control task failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

extern "C" void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    
    if(ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND){
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(initialize_flow_control());
    initialize_wifi();
    ret = initialize_ethernet();
}
