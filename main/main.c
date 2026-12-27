/*! @file
  @brief mruby/cメインエントリポイント

  ボードの初期化，ファイルシステムの初期化，mrbwriteコマンドモードの処理，
  mruby/cプログラムを実行する．
*/

//*********************************************
// main関数で使われるライブラリ
//*********************************************
#include "pico/stdlib.h"
#if PICO_CYW43_SUPPORTED
#include "pico/cyw43_arch.h"
#endif
#include <stdio.h>
#include <stdlib.h>

//*********************************************
// ENABLE LIBRARY written by C (Extensions for Ruby)
//*********************************************
#include "mrubyc.h"
#include "mrbc_pico_gpio.h"
#include "mrbc_pico_pwm.h"
#include "mrbc_pico_adc.h"
#include "mrbc_pico_i2c.h"
#include "mrbc_pico_uart.h"
#include "mrbc_pico_spi.h"
#include "mrbc_pico_bootsel.h"
#include "mrbc_pico_break.h"

#if PICO_CYW43_SUPPORTED
#include "mrbc_pico_cyw43.h"
#endif

//*********************************************
// ENABLE LIBRARY written by C (Utilities)
//*********************************************
#include "bootsel.h"
#include "mrbwrite.h"
#include "vfs.h"

#define MEMORY_SIZE (1024 * 128)
static uint8_t memory_pool[MEMORY_SIZE];

/** @brief プログラムのメイン関数

  ボードの初期化，ファイルシステムの初期化，mrbwriteコマンドモードの処理，
  mruby/cプログラムを実行する．

  @return プログラム終了コード
*/
int main() {
  //************************************
  // ボードの初期化
  //************************************
  stdio_init_all();
#if PICO_CYW43_SUPPORTED
  if (cyw43_arch_init()) {
    panic("cyw43_arch_init() failed");
  }
#endif

  //************************************
  // ファイルシステム初期化
  //************************************
  if (vfs_mount() < 0) {
    printf("ERROR: VFS mount failed\r\n");
    return -1;
  }

  //************************************
  // mrbcwrite モード
  //************************************
  // mrbwriteコマンドモードの待機．
  // a. Enter (CR+LF) が打鍵された場合はコマンドモードに入る．
  // b. BOOTSELボタンが押された場合は実行モードに入る．
  printf("Kani-Board, Please push Enter key to mrbwite mode\r\n");
  while (!bootsel_get()) {
    int cmd = mrbwrite_get_cmd(10 * 1000, NULL, NULL); // 10ミリ秒のタイムアウト
    if (cmd == MRBWRITE_COMMAND_MODE) {
      printf("+OK mruby/c\r\n");
      while (mrbwrite_cmd_mode());
      break; // mrbwriteコマンドモードを抜けた場合は即座に実行モードに入る
    }
  }
  // 書き込みモード終了
  printf("Kani-Board, End mrbwrite mode\r\n");
  printf("Kani-Board, mruby/c v4.0 start\r\n");

  //************************************
  // Rubyコード読み込み
  //************************************
  char filename[16];
  uint32_t size = 0;

  // ライブラリバイトコードの読み込み
  uint32_t lib_count = 0;
  uint8_t **lib_bytecode = NULL;
  while (1) {
    snprintf(filename, sizeof(filename), "lib_%02d.mrbc", lib_count + 1);
    if (vfs_stat_size(filename, &size) < 0 || size == 0) {
      break;
    }
    lib_bytecode = realloc(lib_bytecode, (lib_count + 1) * sizeof(uint8_t *));
    lib_bytecode[lib_count] = calloc(size, sizeof(uint8_t));
    if (lib_bytecode[lib_count] != NULL) {
      vfs_read(filename, lib_bytecode[lib_count], size);
    }
    lib_count++;
  }

  // タスクバイトコードの読み込み
  uint32_t task_count = 0;
  uint8_t **task_bytecode = NULL;
  while (1) {
    snprintf(filename, sizeof(filename), "task_%02d.mrbc", task_count + 1);
    if (vfs_stat_size(filename, &size) < 0 || size == 0) {
      break;
    }
    task_bytecode = realloc(task_bytecode, (task_count + 1) * sizeof(uint8_t *));
    task_bytecode[task_count] = calloc(size, sizeof(uint8_t));
    if (task_bytecode[task_count] != NULL) {
      vfs_read(filename, task_bytecode[task_count], size);
    }
    task_count++;
  }

  //************************************
  // ファイルシステムアンマウント
  //************************************
  vfs_unmount();

  //***************************************
  // Ruby ライブラリ初期化
  //***************************************
  mrbc_init(memory_pool, MEMORY_SIZE);

  mrbc_pico_gpio_gem_init(0);
  mrbc_pico_pwm_gem_init(0);
  mrbc_pico_adc_gem_init(0);
  mrbc_pico_i2c_gem_init(0);
  mrbc_pico_uart_gem_init(0);
  mrbc_pico_spi_gem_init(0);
  mrbc_pico_bootsel_gem_init(0);
  mrbc_pico_break_gem_init(0);

#if PICO_CYW43_SUPPORTED
  mrbc_pico_cyw43_gem_init(0);
#endif

  // Ruby 側のクラス・メソッド定義
  extern const uint8_t myclass_bytecode[];
  mrbc_run_mrblib(myclass_bytecode);

  // ユーザ独自のライブラリのクラス・メソッド定義
  for (uint32_t i = 0; i < lib_count; i++) {
    if (lib_bytecode[i] != NULL) {
      mrbc_run_mrblib(lib_bytecode[i]);
    }
  }

  //***************************************
  // Ruby 実行
  //***************************************
  if (task_count > 0) {
    for (uint32_t i = 0; i < task_count; i++) {
      if (task_bytecode[i] != NULL) {
        mrbc_create_task(task_bytecode[i], 0);
      }
    }
    mrbc_run();
  } else {
    printf("Not task exists.\r\n");
  }

  // バイトコードの解放
  for (uint32_t i = 0; i < task_count; i++) {
    free(task_bytecode[i]);
  }
  free(task_bytecode);
  for (uint32_t i = 0; i < lib_count; i++) {
    free(lib_bytecode[i]);
  }
  free(lib_bytecode);

  return 0;
}
