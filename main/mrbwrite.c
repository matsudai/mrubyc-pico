/*! @file
  @brief mruby/c用のコマンドライン機能

  ユーザーからのコマンド入力を受け取り，解析して適切なコマンド番号を返す機能と，
  バイトコードのヘキサダンプ表示，CRC16計算，mrbwriteコマンドモードの処理を提供する．
*/
#include "mrbwrite.h"
#include "vfs.h"
#include "pico/stdlib.h"
#include "hardware/watchdog.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/** @brief ユーザー入力のコマンド番号取得

  シリアル入力からコマンドを受け取り，対応するコマンド番号を返す．
  write・write_libコマンドの場合は，サイズとCRCパラメータも同時に取得する．

  @param timeout_us タイムアウト時間
  @param size write・write_libコマンドのときに書き込みサイズが設定される．呼び出し側で利用しない場合はNULLを指定可能
  @param crc write・write_libコマンドのときにCRC16（16進表記）の指定があれば設定される．未指定時は-1．呼び出し側で利用しない場合はNULLを指定可能
  @return 下記のコマンド番号
      -2: 正しくないコマンド
      -1: タイムアウト
      0: (CR+LF)   - コマンドモード
      1: reset     - ソフトウェアリセット
      2: execute   - mrubyプログラム実行
      3: write     - タスクのmrubyバイトコード書き込み
      4: write_lib - ライブラリのmrubyバイトコード書き込み
      5: clear     - 書き込み済みバイトコードの消去
      6: help      - コマンド一覧表示（人間用）
      7: version   - バージョン表示
      8: showprog  - 書き込み済みプログラムサイズ表示（人間用）
      9: verify    - バイトコード検証 [DEPRECATED] mrbwrite v1.3で削除
*/
int mrbwrite_get_cmd (uint32_t timeout_us, uint32_t *size, int32_t *crc) {
  const uint32_t buffer_size = 32;
  uint8_t buffer[buffer_size];
  memset(buffer, 0, buffer_size);

  // コマンド入力の受付
  for (int i = 0; i < buffer_size; i++) {
    int input = getchar_timeout_us(timeout_us);
    if (input == PICO_ERROR_TIMEOUT)
      return MRBWRITE_TIMEOUT;
    const uint8_t ch = (uint8_t)(input & 0xFF);
    buffer[i] = ch;
    if (ch == 0x0a) { // LF が入力されたらコマンド入力終了
      break;
    }
  }

  // コマンドを返す
  if (memcmp(buffer, "\r\n", 2) == 0) {
    return MRBWRITE_COMMAND_MODE;
  } else if (memcmp(buffer, "reset\r\n", 7) == 0) {
    return MRBWRITE_RESET;
  } else if (memcmp(buffer, "execute\r\n", 9) == 0) {
    return MRBWRITE_EXECUTE;
  } else if (memcmp(buffer, "write_lib ", 10) == 0) {
    uint32_t arg_size = 0;
    uint32_t arg_crc = 0;
    int argc = sscanf(buffer, "write_lib %d %x\r\n", &arg_size, &arg_crc);
    if (argc < 1) {
      return MRBWRITE_ILLEGAL;
    }
    if (size != NULL) *size = arg_size;
    if (crc != NULL) *crc = (argc == 2) ? (int32_t)arg_crc : -1;
    return MRBWRITE_WRITE_LIB;
  } else if (memcmp(buffer, "write ", 6) == 0) {
    uint32_t arg_size = 0;
    uint32_t arg_crc = 0;
    int argc = sscanf(buffer, "write %d %x\r\n", &arg_size, &arg_crc);
    if (argc < 1) {
      return MRBWRITE_ILLEGAL;
    }
    if (size != NULL) *size = arg_size;
    if (crc != NULL) *crc = (argc == 2) ? (int32_t)arg_crc : -1;
    return MRBWRITE_WRITE;
  } else if (memcmp(buffer, "clear\r\n", 7) == 0) {
    return MRBWRITE_CLEAR;
  } else if (memcmp(buffer, "help\r\n", 6) == 0) {
    return MRBWRITE_HELP;
  } else if (memcmp(buffer, "version\r\n", 9) == 0) {
    return MRBWRITE_VERSION;
  } else if (memcmp(buffer, "showprog\r\n", 10) == 0) {
    return MRBWRITE_SHOWPROG;
  } else if (memcmp(buffer, "verify\r\n", 8) == 0) {
    return MRBWRITE_VERIFY;
  }

  return MRBWRITE_ILLEGAL;
}

/** @brief バイトコードのヘキサダンプ表示

  指定されたバッファのバイトコードを16進数とASCII文字で見やすく表示する．
  デバッグやプログラム確認用途で使用される．

  @param filename 表示対象のファイル名
  @param buffer バイトコードデータが格納されたバッファのポインタ
  @param size バイトコードのサイズ（バイト単位）
  @return void
*/
void mrbwrite_showprog(const char *filename, uint8_t* buffer, uint32_t size) {  
  // ファイル名とヘッダーを表示
  printf("**** %s ****\r\n", filename);
  printf("01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F\r\n");

  // 16バイトごとにヘキサダンプを表示
  for (uint32_t i = 0; i < size; i += 16) {
    printf("%08x: ", i);

    // バイト値をヘキサで表示
    for (int j = 0; j < 16; j++) {
      if (i + j < size) {
        printf("%02x ", buffer[i + j]);
      } else {
        printf("   ");
      }
    }

    // ASCII文字として表示可能な文字を表示
    printf(" | ");
    for (int j = 0; j < 16 && i + j < size; j++) {
      char c = (char)buffer[i + j];
      printf("%c", (c >= 32 && c <= 126) ? c : '.');
    }
    printf(" |\r\n");
  }
}

/** @brief バイトコードのCRC16計算

  指定されたバッファの内容からCRC16チェックサムを計算する．
  生成多項式は0x1021の反射表現0x8408を使用し，LSB-firstで計算した値をビット反転して返す．

  @param buffer 計算対象のバイトコード
  @param size バッファサイズ
  @return CRC16値
*/
uint16_t mrbwrite_crc16(const uint8_t *buffer, uint32_t size) {
  // CRC16初期値と生成多項式の設定
  uint16_t crc = 0x0000;
  const uint16_t poly = 0x8408;

  // CRC16をバイトごとに計算
  for (uint32_t i = 0; i < size; i++) {
    crc ^= buffer[i];
    for (int j = 0; j < 8; j++) {
      if (crc & 0x0001) {
        crc = (crc >> 1) ^ poly;
      } else {
        crc >>= 1;
      }
    }
  }

  return ~crc;
}

/** @brief リセットコマンドの処理

  @return void
*/
static void mrbwrite_cmd_reset() {
  printf("+OK\r\n");
  watchdog_reboot(0, 0, 100);
}

/** @brief 実行コマンドの処理

  @return void
*/
static void mrbwrite_cmd_execute() {
  printf("+OK\r\n");
}

/** @brief バイトコード書き込みコマンドの共通処理

  @param filename_prefix 保存先ファイル名の接頭辞（"task" または "lib"）
  @param buffer_size 書き込むバイトコードのサイズ
  @param crc 期待されるCRC16値（未指定時は-1）
  @return void
*/
static void mrbwrite_cmd_write(const char *filename_prefix, uint32_t buffer_size, int32_t crc) {
  // 書き込み先の決定
  char filename[16];
  uint32_t size = 0;
  for (int i = 1; ; i++) {
    snprintf(filename, sizeof(filename), "%s_%02d.mrbc", filename_prefix, i);
    if (vfs_stat_size(filename, &size) < 0) {
      break;
    }
  }

  uint8_t *buffer = calloc(buffer_size, sizeof(uint8_t));
  uint32_t read_count = 0;
  printf("+OK Write bytecode\r\n");

  // バイトコードの連続読み込み
  for (; read_count < buffer_size; read_count++) {
    int input = getchar_timeout_us(60 * 1000 * 1000);
    if (input == PICO_ERROR_TIMEOUT) {
      break;
    }
    buffer[read_count] = (uint8_t)(input & 0xFF);
  }

  // 書き込み結果の判定とファイル保存
  if (read_count != buffer_size) {
    printf("-ERR Timeout while reading bytecode. Expected %d bytes, got %d bytes.\r\n", buffer_size, read_count);
  } else if (crc >= 0 && mrbwrite_crc16(buffer, buffer_size) != (uint16_t)crc) {
    printf("-ERR CRC mismatch.\r\n");
  } else {
    vfs_write(filename, buffer, buffer_size);
    printf("+DONE\r\n");
  }
  free(buffer);
}

/** @brief ファイル消去コマンドの処理

  @return void
*/
static void mrbwrite_cmd_clear() {
  if (vfs_format() < 0) {
    printf("-ERR Format failed.\r\n");
  } else {
    printf("+OK\r\n");
  }
}

/** @brief ヘルプコマンドの処理

  @return void
*/
static void mrbwrite_cmd_help() {
  printf("+OK\r\n");
  printf("Commands:\r\n");
  printf("  version\r\n");
  printf("  write\r\n");
  printf("  write_lib\r\n");
  printf("  showprog\r\n");
  printf("  clear\r\n");
  printf("  reset\r\n");
  printf("  execute\r\n");
  printf("  verify\r\n");
  printf("+DONE\r\n");
}

/** @brief バージョン表示コマンドの処理

  @return void
*/
static void mrbwrite_cmd_version() {
  printf("+OK mruby/c v4.0 RITE0400 MRBW1.2\r\n");
}

/** @brief プログラム表示コマンドの処理

  @return void
*/
static void mrbwrite_cmd_showprog() {
  uint32_t buffer_size = 0;
  uint8_t *buffer = NULL;
  char filename[16];
  for (int i = 1; ; i++) {
    snprintf(filename, sizeof(filename), "lib_%02d.mrbc", i);
    if (vfs_stat_size(filename, &buffer_size) < 0) {
      break;
    }
    buffer = calloc(buffer_size, sizeof(uint8_t));
    if (buffer != NULL && vfs_read(filename, buffer, buffer_size) > 0) {
      mrbwrite_showprog(filename, buffer, buffer_size);
      free(buffer);
    }
  }
  for (int i = 1; ; i++) {
    snprintf(filename, sizeof(filename), "task_%02d.mrbc", i);
    if (vfs_stat_size(filename, &buffer_size) < 0) {
      break;
    }
    buffer = calloc(buffer_size, sizeof(uint8_t));
    if (buffer != NULL && vfs_read(filename, buffer, buffer_size) > 0) {
      mrbwrite_showprog(filename, buffer, buffer_size);
      free(buffer);
    }
  }
  printf("+DONE\r\n");
}

/** @brief バイトコード検証コマンドの処理 [DEPRECATED] mrbwrite v1.3で削除

  @return void
*/
static void mrbwrite_cmd_verify() {
  uint8_t crc = 0x00;
  if (vfs_crc8("task_01.mrbc", &crc) >= 0) {
    printf("+OK %02x\r\n", crc);
  } else {
    printf("-ERR Not task_01.mrbc exists.\r\n");
  }
}

/** @brief mrbwriteコマンドモードのメイン処理

  ユーザからのコマンドを受け付け，適切な処理を実行する．
  各コマンドに対してバイトコードの書き込み，読み込み，リセットなどを実行する．

  @return 継続時は1，終了時は0を返却する
*/
int mrbwrite_cmd_mode() {
  uint32_t buffer_size = 0;
  int32_t crc = -1;
  // コマンド入力の受付
  int cmd = mrbwrite_get_cmd((uint32_t)3600 * 1000 * 1000, &buffer_size, &crc); // 1時間のタイムアウト

  if (cmd == MRBWRITE_ILLEGAL) {
    printf("-ERR Illegal command.\r\n");
  } else if (cmd == MRBWRITE_TIMEOUT) {
    printf("-ERR Timeout, exiting command mode.\r\n");
  } else if (cmd == MRBWRITE_COMMAND_MODE) {
    printf("+OK mruby/c\r\n");
  } else if (cmd == MRBWRITE_RESET) {
    mrbwrite_cmd_reset();
    return 0;
  } else if (cmd == MRBWRITE_EXECUTE) {
    mrbwrite_cmd_execute();
    return 0;
  } else if (cmd == MRBWRITE_WRITE) {
    mrbwrite_cmd_write("task", buffer_size, crc);
  } else if (cmd == MRBWRITE_WRITE_LIB) {
    mrbwrite_cmd_write("lib", buffer_size, crc);
  } else if (cmd == MRBWRITE_CLEAR) {
    mrbwrite_cmd_clear();
  } else if (cmd == MRBWRITE_HELP) {
    mrbwrite_cmd_help();
  } else if (cmd == MRBWRITE_VERSION) {
    mrbwrite_cmd_version();
  } else if (cmd == MRBWRITE_SHOWPROG) {
    mrbwrite_cmd_showprog();
  } else if (cmd == MRBWRITE_VERIFY) {
    mrbwrite_cmd_verify();
  }
  return 1;
}
