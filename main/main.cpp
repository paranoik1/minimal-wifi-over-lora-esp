// main/main.cpp
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <driver/gpio.h>
#include <esp_log_level.h>
#include <freertos/idf_additions.h>
#include <freertos/projdefs.h>
#include <hal/gpio_types.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "packet.h"
#include "BLEManager.hpp"
#include "lora_transports/lora_transport.h"
#include "settings_lora.hpp"


#define MAX_ITEMS_QUEUE     20
#define LOG_TAG             "main"
#define LOG_TAG_BLE         "BLEManager"
#define GPIO_LED            GPIO_NUM_2


QueueHandle_t server_received_packets_queue;
QueueHandle_t send_packets_queue;
QueueHandle_t lora_config_queue;


// Я не особо разобрался, что такое inline, поэтому просто удалил его навсякий
BLEManagerClass BLEManager;


void queue_send_and_wait(QueueHandle_t queue, void *data) {
    while (1) {
        if (xQueueSend(queue, &data, pdMS_TO_TICKS(20)) != pdTRUE) {
            ESP_LOGD(LOG_TAG, "ОЧередь заполнена, ждем");
            continue;
        } 
        break;
    }
}


/*
Таска для приема сообщений от LoRa и закидваний их в очередь server_received_packets_queue (не занимается проверкой контрольной суммы и ID пользователя)
*/
void task_receive_server_packets(void *pvParameters) {
    uint8_t pkt_raw[MAX_PACKET_SIZE] = {0};
    size_t pkt_expected_size = 0;
    const char* tag = "receive_server_pkt";

    while (1) {
        memset(pkt_raw, 0, pkt_expected_size);
        Packet *pkt = transport_receive_packet(pkt_raw, &pkt_expected_size);

        vTaskDelay(pdMS_TO_TICKS(20));

        if (pkt == NULL) continue;

        int pkt_size = SIZE_METADATA_PACKET + pkt->length_payload + BYTES_AFTER_PAYLOAD;
        if (pkt_expected_size != pkt_size) {
            ESP_LOGE(tag, "Ошибка длины, expeteced = %d, pkt_size = %d", pkt_expected_size, pkt_size);
            free_packet(&pkt);
            continue;
        }

        // длина пакета без crc8
        uint8_t calculated_crc8 = packet_raw_calculate_crc(pkt_raw + 2, pkt_expected_size - 3);
        if (pkt->crc8 != calculated_crc8) {
            ESP_LOGE(tag, "Получен поломаный пакет, отбрасываем");
            free_packet(&pkt);
            continue;
        }

        queue_send_and_wait(server_received_packets_queue, pkt);
    }
}


/*
Таска для отправки сообщений по LoRa (берет пакеты из очереди send_packets_queue)
*/
#define MAX_RETRIES_SEND_PACKET     5

void task_send_packets_to_server(void *pvParameters) {
    const char *tag = "send_pkt";
    char pkt_buff_char[150] = {0};

    while (1) {
        Packet* pkt = NULL;
        if (xQueueReceive(send_packets_queue, &pkt, pdMS_TO_TICKS(20)) != pdTRUE)
            continue;

        if (pkt == NULL) continue;

        packet_to_char_buff(pkt_buff_char, sizeof(pkt_buff_char), pkt);
        ESP_LOGI(tag, "Отправляем пакет: %s", pkt_buff_char);
        memset(pkt_buff_char, 0, sizeof(pkt_buff_char));

        int retries = 0;
        while (1) {
            bool success = transport_send_packet(pkt);
            if (success) {
                ESP_LOGI(tag, "Успешная отправка пакета");
                break;
            }

            if (MAX_RETRIES_SEND_PACKET < retries++) {
                ESP_LOGE(tag, "Не удалось отправить пакет, попыток: %d", retries);
                break;
            }

            ESP_LOGD(tag, "Попытка #%d", retries);
            vTaskDelay(pdMS_TO_TICKS(300));
        }

        free_packet(&pkt);
    }
}


/*
Таска для обработки полученных пакетов (сообщений) от сервера (проверка контрольной суммы, проверка user_id) с последующей отправкой по BLE клиенту
*/
void task_process_server_packets(void *pvParameters) {
    const char* tag = "process_pkt";
    char pkt_buff_char[150] = {0};

    size_t pkt_size = 0;
    uint8_t pkt_raw[MAX_PACKET_SIZE] = {0};

    while (1) {
        Packet *pkt = NULL;
        if (xQueueReceive(server_received_packets_queue, &pkt, pdMS_TO_TICKS(20)) != pdTRUE) 
            continue;

        packet_to_char_buff(pkt_buff_char, sizeof(pkt_buff_char), pkt);
        ESP_LOGD(tag, "%s", pkt_buff_char);
        memset(pkt_buff_char, 0, sizeof(pkt_buff_char));

        int status = packet_to_bytes(pkt, pkt_raw, &pkt_size);
        if (status == 0)
            BLEManager.notifyResponsePacket(pkt_raw, pkt_size);

        free_packet(&pkt);
        vTaskDelay(pdMS_TO_TICKS(12));
    }
}


void __init_queue(QueueHandle_t *queue, const char* error_message) {
    *queue = xQueueCreate(MAX_ITEMS_QUEUE, sizeof(Packet*));
    if (queue == NULL) {
        ESP_LOGE("init_queue", "%s\n", error_message);
        while(1);
    }
}

/*
Инициализация очередей для работы с пакетами в параллельном режиме (ну почти)
*/
void init_queue_tasks() {
    __init_queue(&server_received_packets_queue, "Queue server_received_packets is NULL");
    __init_queue(&send_packets_queue, "Queue send_packets is NULL");
    __init_queue(&lora_config_queue, "Queue lora_config_queue is NULL");
}


void configure_logging() {
    // esp_log_level_set("*", ESP_LOG_INFO);
    esp_log_level_set("BLEManager", ESP_LOG_ERROR);
    esp_log_level_set("process_pkt", ESP_LOG_DEBUG);
    esp_log_level_set("transport", ESP_LOG_DEBUG);
    esp_log_level_set("client_configure_lora", ESP_LOG_DEBUG);
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
}


static void timer_notify_last_rssi(void *params) {
    RSSI last_rssi = get_last_rssi();
    ESP_LOGD("timer_notify_rssi", "Notify RSSI: %d", last_rssi);
    if (last_rssi != 0) 
        BLEManager.notifyRssi(last_rssi);
}


esp_timer_create_args_t timer_args = {
    .callback = &timer_notify_last_rssi,
    .arg = NULL,
    .name = "RSSI Timer",
}; // type: ignore
esp_timer_handle_t timer_handler = NULL;
static volatile bool timer_started_success = false;


/*
Реализации BLE кэлбэков, передаваемых в BLEManagerClass::init()
*/
static void on_subscribe_log(const BLECharacteristic &chr, const BLEConnInfo &conn, uint16_t subValue) {
    // вести счетчик подписчиков (если их ноль, оключать rssi timer)
    ESP_LOGI(LOG_TAG_BLE, "Новый подписчик на уведомления");
    ESP_LOGI(LOG_TAG_BLE, "Подписок: %d", chr.getSubscribedCount());
}


static void on_connect(const BLEServer &s, const BLEConnInfo &conn) {
    ESP_LOGI(LOG_TAG_BLE, "Connected");
    gpio_set_level(GPIO_LED, 1);
    vTaskDelay(pdMS_TO_TICKS(300)); 
    gpio_set_level(GPIO_LED, 0);
}


static void on_disconnect(const BLEServer &server, const BLEConnInfo &conn, uint8_t reason) {
    ESP_LOGI(LOG_TAG_BLE, "Disconnected, reason: 0x%02X", reason);
    for (int i = 0; i < 2; i++) {
        gpio_set_level(GPIO_LED, 1);
        vTaskDelay(pdMS_TO_TICKS(300)); 
        gpio_set_level(GPIO_LED, 0);
        vTaskDelay(pdMS_TO_TICKS(300)); 
    }
}


void on_client_request_packet(BLECharacteristic chr, const BLEConnInfo &conn) {
    const char *tag = "request_pkt";

    ESP_LOGI(tag, "Получен сформированный пакет от клиента...");
    size_t size_packet = 0;
    const uint8_t* pkt_raw = chr.getValue(&size_packet);
    Packet* packet = packet_from_bytes(pkt_raw);

    queue_send_and_wait(send_packets_queue, packet);

    // queue_send_and_wait(client_received_packets_queue, packet);

    if (timer_started_success) {
        ESP_LOGW(tag, "timer уже существует и запущен");
        // esp_timer_dump(stdout);
        return;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_create(&timer_args, &timer_handler));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_periodic(timer_handler, 5 * 1000 * 1000));

    timer_started_success = true;
}


void on_client_configure_lora(BLECharacteristic chr, const BLEConnInfo &conn) {
    xQueueSend(lora_config_queue, &chr, pdMS_TO_TICKS(20));
}


void task_lora_config(void *pvParams) {
    const char *tag = "on_client_configure_lora";

    BLECharacteristic *chr = NULL;
    while (1) {
        if (xQueueReceive(lora_config_queue, &chr, pdMS_TO_TICKS(20)) != pdTRUE)
            continue;

        if (chr == NULL) continue;
        
        String settings = chr->getStringValue();
        ESP_LOGI(tag, "получены настройки: %s, eq_help = %d", settings.c_str(), settings.equals("HELP"));

        if (settings.equals("HELP")) {
            ESP_LOGI(tag, "Получен HELP запрос");
            char help[500] = {0};
            lora_get_config(help, sizeof help);
            ESP_LOGI(tag, "CONFIG: \n%s", help);
            BLEManager.notifyConfigureLoRa(help, strlen(help));
            continue;
        }

        char notify_message[500] = {0};
        esp_err_t err = apply_settings_list(settings, notify_message, sizeof(notify_message));

        if (err != ESP_OK) {
            ESP_LOGE(tag, 
                "Ошибка apply_settings вернул %s, stack: size msg = %d, msg = %s", 
                esp_err_to_name(err), strlen(notify_message), notify_message);
        }

        ESP_LOGI(tag, "отправляем notify, msg_len = %d, msg = %s", strlen(notify_message), notify_message);
        BLEManager.notifyConfigureLoRa(notify_message, strlen(notify_message));
    }
}


extern "C" void app_main(void)
{
    // Инициализация очередей
    init_queue_tasks();
    // Инициализация Arduino runtime
    initArduino();
    // Нужно вызывать после initArduino, в ином случае настройки, сделанные функцией ниже перезапишутся функцией initArduino
    configure_logging();
    // Для работы BLE.h сначало необходимо инициализировать initArduino 
    BLEManagerClass::Callbacks ble_callbacks = {
        .on_connect = on_connect,
        .on_disconnect = on_disconnect,
        .on_subscribe = on_subscribe_log,
    };
    BLEManager.init(ble_callbacks);

    // Инициализациия транспорта (передача и получение пакетов)
    esp_err_t error = lora_init();
    if (error == ESP_FAIL) {
        ESP_LOGE(LOG_TAG, "Ошибка инициализации LoRa");
        while(1);
    }

    BLEManager.onClientRequestPkt(on_client_request_packet);
    BLEManager.onClientConfigureLoRa(on_client_configure_lora);
    BLEManager.startAdvertising();
    printf("BLE Server started successfully!\n");

    xTaskCreate(
        task_receive_server_packets,
        "Receive server packets",
        2048,
        NULL,
        2,
        NULL
    );

    xTaskCreate(
        task_send_packets_to_server,
        "Send packets",
        2048,
        NULL,
        2,
        NULL
    );

    xTaskCreate(
        task_process_server_packets,
        "Process server packets",
        4096,
        NULL,
        1,
        NULL
    );

    xTaskCreate(
        task_lora_config,
        "Process lora config request",
        4096,
        NULL,
        1,
        NULL
    );

    int last_edges = get_transport_edges();

    while (1) {
        int cur_edges = get_transport_edges();

        if (last_edges != cur_edges) {
            ESP_LOGI("ISR", "edges = %d -> %d", last_edges, cur_edges);
            last_edges = cur_edges;
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
