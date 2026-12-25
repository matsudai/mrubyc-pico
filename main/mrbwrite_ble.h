#ifndef MRBWRITE_BLE_H
#define MRBWRITE_BLE_H

#include <stdint.h>
#include <stdbool.h>

// BLE書き込み機能の初期化（広告開始およびstdioドライバ登録）
void mrbwrite_ble_init(void);

// 実行モードへの移行通知（広告停止・以降の切断時に広告を再開しない）
void mrbwrite_ble_set_exec_mode(bool exec_mode);

// BLE接続状態の取得
bool mrbwrite_ble_is_connected(void);

// BLE経由受信フラグのクリア・取得
void mrbwrite_ble_clear_rx_seen(void);
bool mrbwrite_ble_was_rx_seen(void);

// BLEバイトコード受信区間の開始・終了と中断状態の取得
void mrbwrite_ble_begin_bytecode_rx(void);
void mrbwrite_ble_end_bytecode_rx(void);
bool mrbwrite_ble_is_session_aborted(void);

// BLE送信キューの空待ち（上限タイムアウト付き）
void mrbwrite_ble_flush_tx(uint32_t timeout_ms);

// BLE接続の明示切断
void mrbwrite_ble_disconnect(void);

// BLEペアリング受付モードの切替（USB専用コマンドから呼び出す）
void mrbwrite_ble_set_pairing_mode(bool enable);

// BLEボンディング情報の全消去（接続中の場合は切断も行う）
void mrbwrite_ble_clear_bonds(void);

#endif // MRBWRITE_BLE_H
