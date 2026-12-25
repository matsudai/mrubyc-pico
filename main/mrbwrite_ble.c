/*! @file
  @brief BLE経由のmrbwrite書き込みドライバ

  BTstackを用いてmrubyc-esp32（ble_transfer）互換のGATTサービスを構築し，
  pico-sdkのstdioドライバとしてBLE入出力を提供する．
*/

#include "mrbwrite_ble.h"
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/stdio/driver.h"
#include "pico/async_context.h"
#include "pico/unique_id.h"
#include "btstack.h"
#include "ble/att_db_util.h"
#include "ble/le_device_db.h"
#include <stdio.h>
#include <string.h>

// GATT UUID（mrubyc-esp32 ble_transfer互換）
// Service: 7e400001-b5a3-f393-e0a9-e50e24dcca9e
// RX:      7e400002-b5a3-f393-e0a9-e50e24dcca9e
// TX:      7e400003-b5a3-f393-e0a9-e50e24dcca9e
static const uint8_t SVC_UUID[16] = {
  0x7e, 0x40, 0x00, 0x01, 0xb5, 0xa3, 0xf3, 0x93,
  0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e
};
static const uint8_t RX_UUID[16] = {
  0x7e, 0x40, 0x00, 0x02, 0xb5, 0xa3, 0xf3, 0x93,
  0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e
};
static const uint8_t TX_UUID[16] = {
  0x7e, 0x40, 0x00, 0x03, 0xb5, 0xa3, 0xf3, 0x93,
  0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc, 0xca, 0x9e
};

// 広告データ（Flags + 128bit Service UUID リトルエンディアン）
static const uint8_t adv_data[] = {
  0x02, BLUETOOTH_DATA_TYPE_FLAGS, 0x06,
  0x11, BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_128_BIT_SERVICE_CLASS_UUIDS,
  0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
  0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x7e
};

// デバイス名およびスキャン応答データ（起動時にボード固有ID末尾4桁を付与）
#define BLE_DEVICE_NAME_LEN 15 // "Kani-Board-XXXX"
static char device_name[BLE_DEVICE_NAME_LEN + 1];
static uint8_t scan_resp_data[2 + BLE_DEVICE_NAME_LEN];

// 送受信リングバッファ・Prepare Write一時バッファ
#define RX_RING_SIZE 2048
#define TX_RING_SIZE 2048
#define PREP_BUF_SIZE 256
#define CCCD_DISCONNECT_DELAY_MS 30
#define OUT_CHARS_MAX_WAIT_MS 50

static uint8_t rx_ring[RX_RING_SIZE];
static volatile uint16_t rx_head = 0;
static volatile uint16_t rx_tail = 0;

static uint8_t tx_ring[TX_RING_SIZE];
static volatile uint16_t tx_head = 0;
static volatile uint16_t tx_tail = 0;
static volatile bool tx_req_pending = false;

static uint8_t prep_buf[PREP_BUF_SIZE];
static uint16_t prep_len = 0;

static uint16_t rx_handle = 0;
static uint16_t tx_handle = 0;
static uint16_t tx_cccd_handle = 0;

static volatile hci_con_handle_t con_handle = HCI_CON_HANDLE_INVALID;
static volatile bool tx_notify_enabled = false;
static volatile bool pairing_mode = false;
static volatile bool exec_mode = false;
static volatile bool ble_rx_seen = false;
static volatile bool ble_bytecode_rx_active = false;
static volatile bool ble_session_aborted = false;

static btstack_packet_callback_registration_t hci_cb_reg;
static btstack_packet_callback_registration_t sm_cb_reg;
static btstack_context_callback_registration_t tx_can_send_cb;
static btstack_timer_source_t cccd_disconnect_timer;
static async_when_pending_worker_t tx_worker;

static inline uint16_t rx_count(void) {
  return (uint16_t)((rx_head - rx_tail + RX_RING_SIZE) % RX_RING_SIZE);
}

static inline uint16_t rx_free(void) {
  return (uint16_t)(RX_RING_SIZE - 1 - rx_count());
}

static inline uint16_t tx_count(void) {
  return (uint16_t)((tx_head - tx_tail + TX_RING_SIZE) % TX_RING_SIZE);
}

static void start_advertising(void) {
  bd_addr_t null_addr;
  memset(null_addr, 0, sizeof(null_addr));
  gap_advertisements_set_params(0x0030, 0x0060, 0, 0, null_addr, 0x07, 0x00);
  gap_advertisements_set_data(sizeof(adv_data), (uint8_t *)adv_data);
  gap_scan_response_set_data(sizeof(scan_resp_data), scan_resp_data);
  gap_advertisements_enable(1);
}

static void cccd_disconnect_timer_handler(btstack_timer_source_t *ts) {
  (void)ts;
  if (con_handle != HCI_CON_HANDLE_INVALID && !tx_notify_enabled && !exec_mode) {
    gap_disconnect(con_handle);
  }
}

static void on_can_send_now(void *context) {
  (void)context;
  tx_req_pending = false;
  if (con_handle == HCI_CON_HANDLE_INVALID || !tx_notify_enabled) {
    tx_tail = tx_head;
    return;
  }

  uint16_t tail = tx_tail;
  uint16_t head = tx_head;
  uint16_t contig = (head >= tail) ? (head - tail) : (TX_RING_SIZE - tail);
  if (contig == 0) {
    return;
  }

  uint16_t mtu = att_server_get_mtu(con_handle);
  uint16_t max_chunk = (mtu > 3) ? (uint16_t)(mtu - 3) : 20;
  uint16_t n = (contig > max_chunk) ? max_chunk : contig;

  att_server_notify(con_handle, tx_handle, &tx_ring[tail], n);
  tx_tail = (uint16_t)((tail + n) % TX_RING_SIZE);

  if (tx_count() > 0 && !tx_req_pending) {
    tx_req_pending = true;
    tx_can_send_cb.callback = &on_can_send_now;
    if (att_server_request_to_send_notification(&tx_can_send_cb, con_handle) != ERROR_CODE_SUCCESS) {
      tx_req_pending = false;
    }
  }
}

static void tx_worker_fn(async_context_t *ctx, async_when_pending_worker_t *worker) {
  (void)ctx;
  (void)worker;
  if (con_handle != HCI_CON_HANDLE_INVALID && tx_notify_enabled && tx_count() > 0 && !tx_req_pending) {
    tx_req_pending = true;
    tx_can_send_cb.callback = &on_can_send_now;
    if (att_server_request_to_send_notification(&tx_can_send_cb, con_handle) != ERROR_CODE_SUCCESS) {
      tx_req_pending = false;
    }
  }
}

static void ble_stdio_out_chars(const char *buf, int len) {
  if (con_handle == HCI_CON_HANDLE_INVALID || !tx_notify_enabled) {
    return;
  }

  uint32_t waited_ms = 0;
  for (int i = 0; i < len; i++) {
    uint16_t next = (uint16_t)((tx_head + 1) % TX_RING_SIZE);
    if (next == tx_tail) {
      if (exec_mode) {
        break;
      }
      while (next == tx_tail && waited_ms < OUT_CHARS_MAX_WAIT_MS &&
             con_handle != HCI_CON_HANDLE_INVALID && tx_notify_enabled) {
        async_context_set_work_pending(cyw43_arch_async_context(), &tx_worker);
        sleep_ms(1);
        waited_ms++;
      }
      if (next == tx_tail) {
        break;
      }
    }
    tx_ring[tx_head] = (uint8_t)buf[i];
    tx_head = next;
  }
  async_context_set_work_pending(cyw43_arch_async_context(), &tx_worker);
}

static void ble_stdio_out_flush(void) {
  if (con_handle != HCI_CON_HANDLE_INVALID && tx_notify_enabled) {
    async_context_set_work_pending(cyw43_arch_async_context(), &tx_worker);
  }
}

static int ble_stdio_in_chars(char *buf, int len) {
  if (ble_bytecode_rx_active && ble_session_aborted) {
    return 0;
  }
  int n = 0;
  while (n < len && rx_tail != rx_head) {
    buf[n++] = (char)rx_ring[rx_tail];
    rx_tail = (uint16_t)((rx_tail + 1) % RX_RING_SIZE);
  }
  if (n > 0) {
    ble_rx_seen = true;
  }
  return n;
}

static stdio_driver_t stdio_ble = {
  .out_chars = ble_stdio_out_chars,
  .out_flush = ble_stdio_out_flush,
  .in_chars = ble_stdio_in_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
  .crlf_enabled = true,
#endif
};

static uint16_t att_read_callback(hci_con_handle_t h, uint16_t att_handle,
                                  uint16_t offset, uint8_t *buffer, uint16_t buffer_size) {
  (void)h;
  if (att_handle == tx_cccd_handle) {
    uint8_t cccd[2] = { (uint8_t)(tx_notify_enabled ? 1 : 0), 0 };
    return att_read_callback_handle_blob(cccd, 2, offset, buffer, buffer_size);
  }
  return 0;
}

static int att_write_callback(hci_con_handle_t h, uint16_t att_handle,
                              uint16_t transaction_mode, uint16_t offset,
                              uint8_t *buffer, uint16_t buffer_size) {
  (void)h;

  // Prepare / Execute Write のトランザクション処理
  if (transaction_mode == ATT_TRANSACTION_MODE_ACTIVE) {
    if (att_handle != rx_handle) {
      return 0;
    }
    if ((uint32_t)offset + buffer_size > PREP_BUF_SIZE) {
      return ATT_ERROR_INVALID_OFFSET;
    }
    memcpy(&prep_buf[offset], buffer, buffer_size);
    if ((uint16_t)(offset + buffer_size) > prep_len) {
      prep_len = (uint16_t)(offset + buffer_size);
    }
    return 0;
  }
  if (transaction_mode == ATT_TRANSACTION_MODE_VALIDATE) {
    if (prep_len > rx_free()) {
      return ATT_ERROR_INSUFFICIENT_RESOURCES;
    }
    return 0;
  }
  if (transaction_mode == ATT_TRANSACTION_MODE_EXECUTE) {
    for (uint16_t i = 0; i < prep_len; i++) {
      rx_ring[rx_head] = prep_buf[i];
      rx_head = (uint16_t)((rx_head + 1) % RX_RING_SIZE);
    }
    prep_len = 0;
    return 0;
  }
  if (transaction_mode == ATT_TRANSACTION_MODE_CANCEL) {
    prep_len = 0;
    return 0;
  }

  // 通常 Write の処理
  if (att_handle == tx_cccd_handle && buffer_size >= 2) {
    uint16_t val = little_endian_read_16(buffer, 0);
    tx_notify_enabled = (val & 1) != 0;
    if (ble_bytecode_rx_active) {
      ble_session_aborted = true;
    }
    btstack_run_loop_remove_timer(&cccd_disconnect_timer);
    if (!tx_notify_enabled && !exec_mode && con_handle != HCI_CON_HANDLE_INVALID) {
      btstack_run_loop_set_timer_handler(&cccd_disconnect_timer, cccd_disconnect_timer_handler);
      btstack_run_loop_set_timer(&cccd_disconnect_timer, CCCD_DISCONNECT_DELAY_MS);
      btstack_run_loop_add_timer(&cccd_disconnect_timer);
    }
    return 0;
  }

  if (att_handle == rx_handle) {
    if (buffer_size > rx_free()) {
      return ATT_ERROR_INSUFFICIENT_RESOURCES;
    }
    for (uint16_t i = 0; i < buffer_size; i++) {
      rx_ring[rx_head] = buffer[i];
      rx_head = (uint16_t)((rx_head + 1) % RX_RING_SIZE);
    }
    return 0;
  }

  return 0;
}

static void packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
  (void)channel;
  (void)size;
  if (packet_type != HCI_EVENT_PACKET) {
    return;
  }

  switch (hci_event_packet_get_type(packet)) {
    case BTSTACK_EVENT_STATE:
      if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
        if (!exec_mode) {
          start_advertising();
        }
      }
      break;

    case HCI_EVENT_LE_META:
      if (hci_event_le_meta_get_subevent_code(packet) == HCI_SUBEVENT_LE_CONNECTION_COMPLETE) {
        uint8_t status = hci_subevent_le_connection_complete_get_status(packet);
        if (status == 0) {
          con_handle = hci_subevent_le_connection_complete_get_connection_handle(packet);
          tx_notify_enabled = false;
          prep_len = 0;
          btstack_run_loop_remove_timer(&cccd_disconnect_timer);
          gap_advertisements_enable(0);
        }
      }
      break;

    case HCI_EVENT_DISCONNECTION_COMPLETE: {
      hci_con_handle_t h = hci_event_disconnection_complete_get_connection_handle(packet);
      if (h == con_handle) {
        btstack_run_loop_remove_timer(&cccd_disconnect_timer);
        con_handle = HCI_CON_HANDLE_INVALID;
        tx_notify_enabled = false;
        tx_req_pending = false;
        prep_len = 0;
        rx_tail = rx_head;
        tx_tail = tx_head;
        pairing_mode = false;
        if (!exec_mode) {
          start_advertising();
        }
      }
      break;
    }

    case SM_EVENT_JUST_WORKS_REQUEST: {
      hci_con_handle_t h = sm_event_just_works_request_get_handle(packet);
      if (pairing_mode) {
        sm_just_works_confirm(h);
      } else {
        sm_bonding_decline(h);
      }
      break;
    }

    case SM_EVENT_NUMERIC_COMPARISON_REQUEST: {
      hci_con_handle_t h = sm_event_numeric_comparison_request_get_handle(packet);
      sm_bonding_decline(h);
      break;
    }

    case SM_EVENT_PAIRING_COMPLETE:
      pairing_mode = false;
      break;

    default:
      break;
  }
}

/** @brief BLE書き込み機能の初期化

  ボード固有ID付きのデバイス名を生成し，GATTデータベースを構築して
  BLE広告の開始およびstdioドライバの登録を行う．
  cyw43_arch_init() 呼び出し後に実行すること．
*/
void mrbwrite_ble_init(void) {
  char uid[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
  pico_get_unique_board_id_string(uid, sizeof(uid));
  snprintf(device_name, sizeof(device_name), "Kani-Board-%.4s", uid + sizeof(uid) - 5);

  scan_resp_data[0] = (uint8_t)(1 + BLE_DEVICE_NAME_LEN);
  scan_resp_data[1] = BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME;
  memcpy(&scan_resp_data[2], device_name, BLE_DEVICE_NAME_LEN);

  l2cap_init();
  sm_init();
  sm_set_io_capabilities(IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
  sm_set_authentication_requirements(SM_AUTHREQ_BONDING | SM_AUTHREQ_SECURE_CONNECTION);

  att_db_util_init();
  att_db_util_add_service_uuid16(ORG_BLUETOOTH_SERVICE_GENERIC_ACCESS);
  att_db_util_add_characteristic_uuid16(
    ORG_BLUETOOTH_CHARACTERISTIC_GAP_DEVICE_NAME,
    ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
    (uint8_t *)device_name, BLE_DEVICE_NAME_LEN
  );
  att_db_util_add_service_uuid128(SVC_UUID);
  rx_handle = att_db_util_add_characteristic_uuid128(
    RX_UUID,
    ATT_PROPERTY_WRITE | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE | ATT_PROPERTY_DYNAMIC,
    ATT_SECURITY_NONE, ATT_SECURITY_ENCRYPTED, NULL, 0
  );
  tx_handle = att_db_util_add_characteristic_uuid128(
    TX_UUID,
    ATT_PROPERTY_NOTIFY | ATT_PROPERTY_DYNAMIC,
    ATT_SECURITY_ENCRYPTED, ATT_SECURITY_ENCRYPTED, NULL, 0
  );
  tx_cccd_handle = (uint16_t)(tx_handle + 1);

  att_server_init(att_db_util_get_address(), att_read_callback, att_write_callback);

  hci_cb_reg.callback = &packet_handler;
  hci_add_event_handler(&hci_cb_reg);
  sm_cb_reg.callback = &packet_handler;
  sm_add_event_handler(&sm_cb_reg);
  att_server_register_packet_handler(&packet_handler);

  tx_worker.do_work = tx_worker_fn;
  async_context_add_when_pending_worker(cyw43_arch_async_context(), &tx_worker);

  stdio_set_driver_enabled(&stdio_ble, true);
  hci_power_control(HCI_POWER_ON);
}

/** @brief 実行モードへの移行通知

  実行モード移行時に広告を停止し，以降の切断時に広告を再開しないよう設定する．

  @param em trueで実行モード移行
*/
void mrbwrite_ble_set_exec_mode(bool em) {
  exec_mode = em;
  if (em) {
    cyw43_arch_lwip_begin();
    btstack_run_loop_remove_timer(&cccd_disconnect_timer);
    gap_advertisements_enable(0);
    cyw43_arch_lwip_end();
  }
}

/** @brief BLE接続状態の取得

  @return 接続中ならtrue
*/
bool mrbwrite_ble_is_connected(void) {
  return con_handle != HCI_CON_HANDLE_INVALID;
}

/** @brief BLE経由受信フラグのクリア
*/
void mrbwrite_ble_clear_rx_seen(void) {
  ble_rx_seen = false;
}

/** @brief BLE経由受信フラグの取得

  @return BLE経由で受信があった場合true
*/
bool mrbwrite_ble_was_rx_seen(void) {
  return ble_rx_seen;
}

/** @brief BLEバイトコード受信区間の開始
*/
void mrbwrite_ble_begin_bytecode_rx(void) {
  ble_session_aborted = false;
  ble_bytecode_rx_active = true;
}

/** @brief BLEバイトコード受信区間の終了
*/
void mrbwrite_ble_end_bytecode_rx(void) {
  ble_bytecode_rx_active = false;
  ble_session_aborted = false;
  ble_rx_seen = false;
}

/** @brief BLEセッション中断フラグの取得

  @return バイトコード受信中にCCCD変更によるセッション中断が発生した場合true
*/
bool mrbwrite_ble_is_session_aborted(void) {
  return ble_session_aborted;
}

/** @brief BLE送信キューの空待ち

  送信キューが空になるまで最大timeout_msミリ秒待機する．

  @param timeout_ms 最大待機時間（ミリ秒）
*/
void mrbwrite_ble_flush_tx(uint32_t timeout_ms) {
  uint32_t waited = 0;
  while (tx_count() > 0 && con_handle != HCI_CON_HANDLE_INVALID &&
         tx_notify_enabled && waited < timeout_ms) {
    async_context_set_work_pending(cyw43_arch_async_context(), &tx_worker);
    sleep_ms(5);
    waited += 5;
  }
}

/** @brief BLE接続の明示切断
*/
void mrbwrite_ble_disconnect(void) {
  cyw43_arch_lwip_begin();
  if (con_handle != HCI_CON_HANDLE_INVALID) {
    gap_disconnect(con_handle);
  }
  cyw43_arch_lwip_end();
}

/** @brief BLEペアリング受付モードの切替

  @param enable trueでペアリング要求を受け入れる
*/
void mrbwrite_ble_set_pairing_mode(bool enable) {
  pairing_mode = enable;
}

/** @brief BLEボンディング情報の全消去

  保存されているボンディング情報をすべて削除し，接続中の場合は切断する．
*/
void mrbwrite_ble_clear_bonds(void) {
  cyw43_arch_lwip_begin();
  int max = le_device_db_max_count();
  for (int i = 0; i < max; i++) {
    int addr_type = BD_ADDR_TYPE_UNKNOWN;
    bd_addr_t addr;
    le_device_db_info(i, &addr_type, addr, NULL);
    if (addr_type != BD_ADDR_TYPE_UNKNOWN) {
      gap_delete_bonding((bd_addr_type_t)addr_type, addr);
    }
  }
  if (con_handle != HCI_CON_HANDLE_INVALID) {
    gap_disconnect(con_handle);
  }
  pairing_mode = false;
  cyw43_arch_lwip_end();
}
