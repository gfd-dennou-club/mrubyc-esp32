#include <stdio.h>
#include <string.h>
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_log.h"
#include "mrubyc.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define MSG_QUEUE_SIZE 128
#define MSG_MAX_LEN    64

#define ESPNOW_CHANNEL 1

static const char* TAG = "ESPNow";
static uint8_t receiver_mac[ESP_NOW_ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct {
  char data[MSG_MAX_LEN];
} espnow_message_t;

static QueueHandle_t msg_queue = NULL;

/* 診断用カウンタ */
static volatile uint32_t received_count = 0;
static volatile uint32_t dropped_count = 0;
static volatile uint32_t truncated_count = 0;
static volatile uint32_t cleared_count = 0;


static bool initialize_message_queue(void)
{
  if (msg_queue != NULL) {
    return true;
  }

  msg_queue = xQueueCreate(
    MSG_QUEUE_SIZE,
    sizeof(espnow_message_t)
  );

  if (msg_queue == NULL) {
    ESP_LOGE(TAG, "Failed to create ESP-NOW message queue");
    return false;
  }

  ESP_LOGI(
    TAG,
    "ESP-NOW message queue created: %d messages, %d bytes each",
    MSG_QUEUE_SIZE,
    MSG_MAX_LEN
  );

  return true;
}

static void
esp_now_recv_cb( const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
  if (msg_queue == NULL || data == NULL || len <= 0) {
    return;
  }

  espnow_message_t message = {0};

  int copy_len = len;

  if (copy_len >= MSG_MAX_LEN) {
    copy_len = MSG_MAX_LEN - 1;
    truncated_count++;
  }
  
  memcpy(message.data, data, copy_len);
  message.data[copy_len] = '\0';
  
  received_count++;

  /*
   * ESP-NOWコールバックはISRではなくWi-Fiタスクから
   * 呼ばれるため、xQueueSend()を使用する。
   *
   * 待ち時間は0。Wi-Fiタスクをブロックしない。
   */
  if (xQueueSend(msg_queue, &message, 0) != pdTRUE) {
    dropped_count++;
  }
}

static bool parse_mac_address(const char *str, uint8_t mac[ESP_NOW_ETH_ALEN])
{
  unsigned int value[ESP_NOW_ETH_ALEN];

  int count = sscanf(
    str,
    "%02x:%02x:%02x:%02x:%02x:%02x",
    &value[0],
    &value[1],
    &value[2],
    &value[3],
    &value[4],
    &value[5]
  );

  if (count != ESP_NOW_ETH_ALEN) {
    return false;
  }

  for (int i = 0; i < ESP_NOW_ETH_ALEN; i++) {
    if (value[i] > 0xff) {
      return false;
    }
    
    mac[i] = (uint8_t)value[i];
  }
  
  return true;
}

/*
 * constructor
 */
static void mrbc_esp32_espnow_new(mrbc_vm *vm, mrbc_value v[], int argc)
{
  v[0] = mrbc_instance_new(vm, v[0].cls, 0);
  mrbc_instance_call_initialize( vm, v, argc );
  vTaskDelay(100 / portTICK_PERIOD_MS);  
}

static void mrbc_esp32_espnow_initialize(mrb_vm* vm, mrb_value* v, int argc) {
  const char* mode = (const char*)GET_STRING_ARG(1);
  const char* mode_send = "send" ;
  const char* mode_recv = "recv" ;

  
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE));
  
  ESP_ERROR_CHECK(esp_now_init());

  if (strcmp(mode, mode_send) == 0){

    //第 2 引数があればユニキャスト送信
    if (argc >= 2) {
      const char *mac_string = (const char *) GET_STRING_ARG(2);
      if (!parse_mac_address(mac_string, receiver_mac)) {
	ESP_LOGE(TAG, "Invalid MAC address: %s", mac_string);
	return;
      }
    }

    esp_now_peer_info_t peer_info = {};
    memcpy(peer_info.peer_addr, receiver_mac, ESP_NOW_ETH_ALEN);    
    peer_info.channel = ESPNOW_CHANNEL;
    peer_info.encrypt = false;
    esp_now_add_peer(&peer_info);
    ESP_LOGI(TAG, "ESP-NOW Senser initialized.\n");
    return;
    
  }else if (strcmp(mode, mode_recv) == 0){
    
    if (!initialize_message_queue()) {
      ESP_LOGE(TAG, "Failed to initialize message queue");
      return;
    }
    
    esp_err_t ret = esp_now_register_recv_cb(esp_now_recv_cb);
    
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "esp_now_register_recv_cb failed: %s", esp_err_to_name(ret));
      return;
    }
    ESP_LOGI(TAG, "ESP-NOW Receiver initialized.");
    return;

  } else{
    ESP_LOGE(TAG, "ESP-NOW unknown mode, stop");
  }
}

static void mrbc_esp32_espnow_send(mrb_vm* vm, mrb_value* v, int argc) {
  const char* msg = (const char*)GET_STRING_ARG(1);

  if (msg == NULL) {
    ESP_LOGE(TAG, "Message is NULL");
    SET_FALSE_RETURN();
    return;
  }

  //esp_err_t ret = esp_now_send( broadcast_mac, (const uint8_t *)msg, strlen(msg) );
  esp_err_t ret = esp_now_send( receiver_mac, (const uint8_t *)msg, strlen(msg) );

  if (ret != ESP_OK) {
    ESP_LOGE( TAG, "esp_now_send failed: %s (0x%x)", esp_err_to_name(ret), ret );
    SET_FALSE_RETURN();
    return;
  }
  
  ESP_LOGD(TAG, "send requested: \"%s\", len=%d", msg, (int)strlen(msg) );
  SET_TRUE_RETURN();  
}

static void
mrbc_esp32_espnow_recv(mrb_vm *vm, mrb_value *v, int argc)
{
  if (msg_queue == NULL) {
    SET_NIL_RETURN();
    return;
  }  
  espnow_message_t message;
  
  if (xQueueReceive(msg_queue, &message, 0) == pdTRUE) {
    mrbc_value str = mrbc_string_new_cstr(vm, message.data);
    SET_RETURN(str);
  } else {
    SET_NIL_RETURN();
  }
}

static void
mrbc_esp32_espnow_recv_first(mrb_vm *vm, mrb_value *v, int argc)
{
  if (msg_queue == NULL) {
    SET_NIL_RETURN();
    return;
  }

  espnow_message_t first;

  /*
   * 最初に届いた1件を取得する。
   */
  if (xQueueReceive(msg_queue, &first, 0) != pdTRUE) {
    SET_NIL_RETURN();
    return;
  }

  /*
   * 残りの件数を調べて、すべて破棄する。
   */
  UBaseType_t waiting =
    uxQueueMessagesWaiting(msg_queue);

  xQueueReset(msg_queue);
  cleared_count += (uint32_t)waiting;

  first.data[MSG_MAX_LEN - 1] = '\0';

  mrbc_value str =
    mrbc_string_new_cstr(vm, first.data);

  SET_RETURN(str);
}

static void
mrbc_esp32_espnow_recv_last(mrb_vm *vm, mrb_value *v, int argc)
{
  if (msg_queue == NULL) {
    SET_NIL_RETURN();
    return;
  }

  espnow_message_t message;
  espnow_message_t latest;
  bool found = false;

  while (xQueueReceive(msg_queue, &message,0) == pdTRUE) {
    latest = message;
    found = true;
  }

  if (!found) {
    SET_NIL_RETURN();
    return;
  }

  latest.data[MSG_MAX_LEN - 1] = '\0';

  mrbc_value str =
    mrbc_string_new_cstr(vm, latest.data);

  SET_RETURN(str);
}

static void
mrbc_esp32_espnow_stats(mrb_vm *vm, mrb_value *v, int argc)
{
  uint32_t waiting = 0;

  if (msg_queue != NULL) {
    waiting =
      (uint32_t)uxQueueMessagesWaiting(msg_queue);
  }

  char buf[128];

  snprintf(
    buf,
    sizeof(buf),
    "received=%lu waiting=%lu dropped=%lu truncated=%lu",
    (unsigned long)received_count,
    (unsigned long)waiting,
    (unsigned long)dropped_count,
    (unsigned long)truncated_count
  );

  mrbc_value str = mrbc_string_new_cstr(vm, buf);
  SET_RETURN(str);
}

void mrbc_esp32_espnow_gem_init(struct VM* vm) {
  struct RClass* mrbc_class_espnow = mrbc_define_class(vm, "ESPNow", mrbc_class_object);
  mrbc_define_method(vm, mrbc_class_espnow, "new",        mrbc_esp32_espnow_new);
  mrbc_define_method(vm, mrbc_class_espnow, "initialize", mrbc_esp32_espnow_initialize);
  mrbc_define_method(vm, mrbc_class_espnow, "send",       mrbc_esp32_espnow_send);
  mrbc_define_method(vm, mrbc_class_espnow, "recv",       mrbc_esp32_espnow_recv);
  mrbc_define_method(vm, mrbc_class_espnow, "recv_first", mrbc_esp32_espnow_recv_first);
  mrbc_define_method(vm, mrbc_class_espnow, "recv_last",  mrbc_esp32_espnow_recv_last);
  mrbc_define_method(vm, mrbc_class_espnow, "stats",      mrbc_esp32_espnow_stats);
}
