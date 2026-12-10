# Third-Party Licenses

本專案自有程式碼以根目錄 [LICENSE](LICENSE)（MIT）授權。以下為 repo 內 vendored 的第三方元件；
各元件保留原始檔頭版權聲明，原始授權全文放在下表「授權檔」欄的位置（未改原文）。
版本均由原始碼標頭 / version 巨集讀出。

| 元件 | 版本 | 上游 | 授權 (SPDX) | 路徑 | 授權檔 |
|---|---|---|---|---|---|
| Mbed TLS | 3.6.6 (`MBEDTLS_VERSION_STRING`) | https://github.com/Mbed-TLS/mbedtls | `Apache-2.0 OR GPL-2.0-or-later`，**本專案選用 Apache-2.0** | `Shared/Src/mbedtls/`、`Shared/Inc/mbedtls/` | `Shared/Src/mbedtls/LICENSE`、`Shared/Inc/mbedtls/LICENSE`（取自 tag v3.6.6） |
| nanopb | 1.0.0-dev (`NANOPB_VERSION`) | https://github.com/nanopb/nanopb | `Zlib` | `Shared/Src/nanopb/`、`Shared/Inc/nanopb/` | `Shared/Src/nanopb/LICENSE.txt`、`Shared/Inc/nanopb/LICENSE.txt`（取自 master） |
| micro-ecc | 未標版本（檔頭 Copyright 2014 Kenneth MacKay） | https://github.com/kmackay/micro-ecc | `BSD-2-Clause` | `Shared/Src/uECC.c`、`Shared/Inc/uECC.h`、`Shared/Inc/uECC_vli.h` | `Shared/Src/LICENSE.micro-ecc.txt`、`Shared/Inc/LICENSE.micro-ecc.txt` |
| FatFs (ChaN) | R0.15 w/patch1 | http://elm-chan.org/fsw/ff/ | FatFs License（1-clause BSD 風格；SPDX 無專屬 ID，近似 `BSD-1-Clause`） | `Targets/stm32f103ze/Middlewares/Third_Party/FatFs/src/`（`ff.c`、`ff.h`、`ffunicode.c`、`diskio.h`、`integer.h`、`ffconf.h` 範本） | `Targets/stm32f103ze/Middlewares/Third_Party/FatFs/LICENSE.txt`（取自 ff15.zip） |
| FlashDB (Armink) | 2.1.99 (`FDB_SW_VERSION`) | https://github.com/armink/FlashDB | `Apache-2.0` | `Targets/stm32f103ze/Middlewares/Third_Party/FlashDB/` | `Targets/stm32f103ze/Middlewares/Third_Party/FlashDB/LICENSE` |
| FreeRTOS Kernel | V10.3.1 | https://github.com/FreeRTOS/FreeRTOS-Kernel | `MIT` | `Targets/stm32f103ze/Middlewares/Third_Party/FreeRTOS/` | `Targets/stm32f103ze/Middlewares/Third_Party/FreeRTOS/Source/LICENSE`（原已存在） |
| FreeRTOS Kernel | V10.0.1 | https://github.com/FreeRTOS/FreeRTOS-Kernel | `MIT` | `Targets/stm32f051c8/Middlewares/Third_Party/FreeRTOS/` | `Targets/stm32f051c8/Middlewares/Third_Party/FreeRTOS/Source/LICENSE`（V10.0.1 上游無獨立授權檔，逐字取自該版 `tasks.c` 檔頭） |
| CMSIS-RTOS2 wrapper (ARM / ST) | 隨 STM32Cube FreeRTOS 發行 | https://github.com/ARM-software/CMSIS_5 | `Apache-2.0`（檔頭聲明） | `Targets/*/Middlewares/Third_Party/FreeRTOS/Source/CMSIS_RTOS_V2/` | 檔頭 |

## 備註

- `Targets/stm32f103ze-bootloader/FatFs/` 只有本專案自寫的 `bl_diskio.c` 與 `ffconf.h`（組態），實際 FatFs 原始碼共用 `Targets/stm32f103ze/.../FatFs`，故沿用上列授權。
- `sd_diskio.c` 為本專案自寫的 disk I/O 層（MIT）。
- 授權相容性：上列皆為 permissive 授權，可與 MIT 一同散佈。Mbed TLS 依雙授權條款選用 Apache-2.0，避免 GPL 義務；散佈原始碼或韌體時須保留 Apache-2.0 授權文與版權聲明（Apache-2.0 §4）。
