<p align="center">
  <img src=".github/badges/architecture-rating-8-3-10-gold-1288e74a.svg" alt="Architecture Rating">
  <img src=".github/badges/architecture-mvvm-embedded-gold-8dc9dd1c.svg" alt="Architecture">
  <img src=".github/badges/f103-03234b-f76163c7.svg" alt="STM32">
  <img src=".github/badges/rtos-freertos-00a86b-a0b2fe1f.svg" alt="FreeRTOS">
  <img src=".github/badges/language-c-20-00599c-78428611.svg" alt="C++">
  <img src=".github/badges/license-mit-green-544c7119.svg" alt="License">
  <img src=".github/badges/coverage-67-8-lcov-20261210.svg" alt="Coverage (lcov line, 2026-12-10)">
  <img src=".github/badges/tests-44-passing-20261226.svg" alt="Tests">
</p>

<h1 align="center">Arcana Embedded STM32</h1>

<p align="center">
  <strong>Multi-target embedded platform with MVVM architecture, ArcanaTS time-series database, and Observable pub/sub pattern for STM32 microcontrollers</strong>
</p>

<p align="center">
  <a href="#targets">Targets</a> •
  <a href="#architecture">Architecture</a> •
  <a href="#directory-structure">Structure</a> •
  <a href="#features">Features</a> •
  <a href="#quality--cicd">Quality</a> •
  <a href="#build">Build</a> •
  <a href="#pros--cons">Pros & Cons</a>
</p>

---

## Start here

| Task | Command / rule |
|---|---|
| AI coding agents (Claude Code, Codex, Cursor, Copilot, Gemini) | Read [`AGENTS.md`](AGENTS.md) first — it is the single source of the layering rules. A task is not done until `tools/arch-check.sh` exits 0. |
| New product | `tools/new-app.sh <app-name> <dest-dir>` — copies the full layered skeleton + `AGENTS.md` + checks and installs the git hooks. Do **not** copy individual folders into a new project: the rules and checks would not come along. |
| New service | `tools/new-service.sh <Name>` |
| Fresh clone of this repo | Run `tools/install-hooks.sh` once (git does not install hooks on clone). |
| Architecture check | `tools/arch-check.sh` — needs Docker only; pulls the pinned arch-qube image (version in `tools/arch-qube.version`, kept current by Renovate) from public ghcr.io, no login. No Docker: use the `pipx` command in `AGENTS.md`. |
| No CI server needed | Run `tools/arch-check.sh` before every commit/PR (AI agents must run it before reporting done). If you do have CI, wire the same script in. |

## Targets

| Target | MCU | RAM | Flash | Features |
|--------|-----|-----|-------|----------|
| **STM32F051C8** | Cortex-M0, 48MHz | 8KB | 64KB | Observable + Command Pattern + Wire Protocol |
| **STM32F103ZET6** | Cortex-M3, 72MHz | 64KB | 512KB | MVVM LCD + ArcanaTS SD + ECG + BLE + WiFi/MQTT |

### F103 Board: 野火霸道 V2

- 3.2" ILI9341 TFT LCD (240x320, FSMC)
- 32GB SD card (SDIO 4-bit, exFAT)
- ESP8266 WiFi (AT commands, NTP)
- HC-08 BLE 4.0 (USART2, transparent UART via FFE0/FFE1)
- DHT11 temperature, MPU6050 IMU, AP3216C light
- fireDAP CMSIS-DAP debugger

---

## Architecture

### MVVM Pattern (F103)

```
┌─────────────────────────────────────────────────────────┐
│  Controller::wireViews()                                │
│                                                         │
│  // ViewModel ← Service outputs                         │
│  sViewModel.input.SensorData   = SensorService.output   │
│  sViewModel.input.StorageStats = AtsStorage.output      │
│  sViewModel.input.BaseTimer    = TimerService.output    │
│                                                         │
│  // View ← ViewModel + LCD hardware                     │
│  sMainView.input.viewModel = &sViewModel                │
│  sMainView.input.lcd       = &LcdService.getDisplay()   │
└─────────────────────────────────────────────────────────┘
```

**Dependency direction: `View → ViewModel → Service`**

```
┌──────────┐     ┌──────────────┐     ┌─────────────────┐
│  View    │────▶│  ViewModel   │────▶│    Service       │
│ MainView │     │ LcdViewModel │     │ SensorService    │
│          │     │              │     │ TimerService     │
│ render() │◀────│ dirty flags  │◀────│ AtsStorageService│
│ ECG queue│     │ Observable   │     │ SdBenchService   │
│ LCD mutex│     │ callbacks    │     │ WifiService      │
└──────────┘     └──────────────┘     └─────────────────┘
     │                                        │
     ▼                                        ▼
┌──────────┐                          ┌─────────────────┐
│  Driver  │                          │    Common        │
│IDisplay  │◀─Ili9341Display(adapter) │ ChaCha20, Clock  │
│ SdCard   │                          │ DeviceKey, Font  │
└──────────┘                          └─────────────────┘
```

### Observable Pattern (Shared)

```
Service.publish(model)
    │
    ▼
ObservableDispatcher (dual priority queue: 8 normal + 4 high)
    │
    ├──▶ ViewModel.onSensorData()  → dirty |= DIRTY_TEMP
    ├──▶ ViewModel.onBaseTimer()   → dirty |= DIRTY_TIME
    ├──▶ ViewModel.onStorageStats()→ dirty |= DIRTY_STORAGE
    └──▶ ViewModel.onMqttConn()   → dirty |= DIRTY_MQTT
                                          │
                                   xTaskNotifyGive(renderTask)
                                          │
                                          ▼
                                   View.processRender()
```

### CommandBridge (Transport-Agnostic Commands)

```mermaid
flowchart TB
    subgraph ISR["ISR Layer"]
        BLE_ISR["USART2 ISR<br/>(byte-by-byte)"]
    end

    subgraph RX["RX Pipeline"]
        RING["Ring Buffer<br/>128 bytes, lock-free"]
        ASM["FrameAssembler<br/>state machine"]
        SUBMIT_BLE["submitFrame(BLE)"]
        SUBMIT_MQTT["submitFrame(MQTT)"]
        RXQ["RX Frame Queue<br/>(4 slots)"]
    end

    subgraph BRIDGE["CommandBridge"]
        TASK_RX["bridgeTask<br/>xQueueReceive (blocking)"]
        DEFRAME["FrameCodec::deframe()<br/>CRC-16 verify + sid extract"]
        GATE["Session gate<br/>sid 0x00: key exchange only<br/>sid 0x10: verify + decrypt"]
        EXEC["Command Execute<br/>9 registered commands"]
        FRAME["Encrypt + FrameCodec::frame()"]
        SEND["sendFrame()<br/>route by transport"]
    end

    subgraph TRANSPORT["Transport Layer"]
        HC08["HC-08 BLE<br/>USART2 @ 9600"]
        ESP["ESP8266 MQTT<br/>USART3 AT cmd"]
    end

    subgraph PHONE["External"]
        APP["Phone App<br/>(BLE FFE1)"]
        CLOUD["MQTT Broker"]
    end

    BLE_ISR -->|"isr_onRxByte()"| RING
    RING -->|"processRxRing()"| ASM
    ASM -->|"complete frame"| SUBMIT_BLE
    ESP -->|"MQTT PUBLISH payload"| SUBMIT_MQTT
    SUBMIT_BLE --> RXQ
    SUBMIT_MQTT --> RXQ
    RXQ --> TASK_RX
    TASK_RX --> DEFRAME
    DEFRAME --> GATE
    GATE --> EXEC
    EXEC --> FRAME
    FRAME --> SEND
    SEND -->|"BLE"| HC08
    SEND -->|"MQTT, hex text"| ESP
    HC08 <--> APP
    ESP <--> CLOUD
```

#### Frame Reassembly (BLE MTU=20)

HC-08 BLE 4.0 splits frames larger than 20 bytes across multiple UART IDLE events.
`FrameAssembler` is a byte-level state machine that handles both fragmentation and concatenation:

| Problem | Solution |
|---------|----------|
| **Fragmentation** (MTU splits) | State machine accumulates bytes across multiple IDLE events |
| **Concatenation** (multi-frame) | Scans for `0xAC DA` magic, loops to extract all frames |
| **Corruption** (bad CRC) | `FrameCodec::deframe()` rejects, logs `[CMD] Bad frame` |
| **Backpressure** | Ring buffer drops bytes when full; the RX queue drops frames when full |

#### Registered Commands

| Cluster | ID | Command | Response |
|---------|-----|---------|----------|
| System 0x00 | 0x01 | Ping | tick:4LE |
| System 0x00 | 0x02 | GetFirmwareVersion | `__DATE__` string |
| System 0x00 | 0x03 | GetCompileDateTime | `__DATE__ __TIME__` |
| System 0x00 | 0x04 | SafeEject | none; stops recording and closes the database |
| Device 0x02 | 0x01 | GetDeviceModel | "STM32F103ZE" |
| Device 0x02 | 0x02 | GetSerialNumber | UID 12-byte hex |
| Sensor 0x01 | 0x02 | GetTemperature | temp*10:2LE |
| Sensor 0x01 | 0x03 | GetAccel | ax:2LE ay:2LE az:2LE |
| Sensor 0x01 | 0x04 | GetLight | als:2LE ps:2LE |

Same FrameCodec wire protocol (magic `0xAC DA` + CRC-16) for both transports.
New commands register once in CommandBridge, available on BLE + MQTT simultaneously.

#### StreamId Routing

| sid | Direction | Meaning |
|-----|-----------|---------|
| `0x00` | RX/TX | Key exchange in clear. Any other request is answered with status `AuthRequired` (5) and not executed |
| `0x10` | RX/TX | ChaCha20 + HMAC-SHA256 encrypted command, needs a session |
| `0x20` | TX (push) | ChaCha20 encrypted sensor stream (BleServiceImpl 1Hz) |

BLE sensor push (1Hz, sid=0x20) — ChaCha20 encrypted + FrameCodec, decoded by `tools/ble-sensor-monitor.js`:
```
[FrameCodec: magic=0xAC DA, sid=0x20]
payload: [nonce:12] ChaCha20{ protobuf SensorData: temp_x10 ax ay az als ps }
```
The nonce is `[tick:4][salt:8]`. BLE and MQTT each draw a random salt at every boot, so a restart
does not repeat a nonce under the stored comm_key. Receivers read the nonce from the message and
need no update. The stream carries no authentication tag: a receiver cannot tell a changed
reading from a real one.

#### Command Session

1. The client sends its P-256 public key in clear (sid 0x00, cluster 0x04, command 0x01).
2. The device answers with its own ephemeral public key and HMAC-SHA256(device key, both
   public keys). A client that holds the device key knows it talks to that device.
3. Both sides derive the session key: HKDF-SHA256(ECDH secret, salt = device key).
4. Every command and response is `[nonce:12][ChaCha20 ciphertext][HMAC-SHA256:32]` on sid 0x10.

| Property | How |
|----------|-----|
| No command without a session | Checked in `CommandBridge` before the command is looked up, the same for BLE and MQTT |
| Replay | The nonce starts with a counter. Each counter value is accepted once, and never a lower one |
| Two directions, one key | Nonce byte 8 is 0 from the client and 1 from the device. The device refuses frames that carry its own mark |
| One session per transport | One for BLE, one for MQTT. A new key exchange replaces the old session |
| MQTT responses | Published as hex text. The longest frame (the 109-byte key exchange response) fits; a frame that would not fit is refused, not cut |

The key exchange request itself is not authenticated: a stranger cannot get a usable session
without the device key, but can end the current one.

**Updating.** The frame version stays 1. Firmware up to 1.2.12 executed plaintext commands and
cut MQTT responses at 64 bytes, so these belong together:

| You have | What happens | What to do |
|----------|--------------|------------|
| New firmware, client that sends plaintext commands | `AuthRequired`, nothing is executed | Update the client: key exchange first |
| New firmware, older client that already uses a session over BLE | Works | — |
| New firmware, client that publishes the text `eject` | Ignored | Send SafeEject (0x00, 0x04) in a session |
| Older firmware, tools from this version | The tools say that the firmware must be updated | Update the firmware |

Known answers for the whole session are in `Tests/vectors/command_session.txt`; the C++ host
tests, `tools/tests` and `tools/ble-cmd-test` check the same file.

### Display Abstraction Layer

```
Output (Display)                  Input (Keys)
─────────────                     ──────────────
Controller (wiring)               KEY1(PA0) KEY2(PC13)
     │                                 │
Ili9341Lcd ──► Ili9341Display ──► IDisplay* (g_display)
(HW driver)     (Adapter)              │
                                 ┌─────┴──────────┐
                              MainView          Toast
                           (processRender)   (repaint-on-top)
                                 │
                          WidgetGroup (future)
                        ┌──┬──┬──┬──┐
                     [Btn][Chk][Sld][Rad]...
```

| Component | Location | Purpose |
|-----------|----------|---------|
| `IDisplay` | `Shared/Inc/display/` | Abstract interface — View never sees hardware |
| `Ili9341Display` | `Services/Driver/` | Adapter: delegates to Ili9341Lcd |
| `MutexDisplay` | `Shared/Inc/view/` | Thread-safe decorator (disabled: 88B RAM) |
| `DisplayStatus` | `Shared/Inc/view/` | statusLine() + toast() + headerBar() |
| `Widget` | `Shared/Inc/view/` | Base widget + WidgetGroup + focus navigation |
| `FormWidgets` | `Shared/Inc/view/` | Label, Checkbox, RadioGroup, Slider, ProgressBar |
| `DialogWidgets` | `Shared/Inc/view/` | AlertDialog, ConfirmDialog, Toast |
| `ViewManager` | `Services/View/` | Stack navigation: push/pop + swipe switching |
| `DisplayConfig` | `Shared/Inc/view/` | Feature flags — compile-time on/off (zero cost) |

**Toast: repaint-on-top** — ILI9341 has no hardware layers, MCU has no RAM for framebuffer (240x320x2=150KB > 64KB RAM). Toast redraws every render cycle as the last step in `processRender()`. On dismiss, `onEnter()` + `dirty=0xFF` forces full screen rebuild.

Services do not draw: `showToast(output.Toasts, kind, text, ms)` reaches `MainViewModel`, which hands it to `MainView` once as an `LcdEffect`. A newer toast replaces one that was not shown yet.

### ArcanaTS v2 (Time-Series Database)

- Cross-platform: PAL interfaces (IFilePort, ICipher, IMutex)
- Multi-channel: up to 8 sensors per .ats file
- Designed for 1kHz writes (target rate; not measured in CI)
- ChaCha20 encryption, CRC-32 integrity
- Daily rotation + device.ats lifecycle DB

---

## Directory Structure

### Layered Architecture (aligned with arcana-embedded-esp32 + arcana-android `app/src/main/`)

Restructured 2026-04-24.
Top-level `Main/` is PascalCase to match ST CubeMX siblings (`Core/`, `Drivers/`,
`Middlewares/`); layered subdirs are lowercase per the ESP32/Android convention.

```
Targets/stm32f103ze/
├── Main/                               # Business code (was: Services/)
│   ├── App.cpp                         # extern "C" App_Init/App_Run entry
│   ├── AppContainer.{hpp,cpp}          # DI container, 5-phase lifecycle
│   ├── service/                        # Service pattern: interfaces at root
│   │   ├── ITimerService.hpp, LcdService.hpp, SensorService.hpp, ...
│   │   ├── AtsStorageService.hpp, SdBenchmarkService.hpp
│   │   ├── WifiService.hpp, MqttService.hpp, BleService.hpp
│   │   ├── CommandBridge.hpp           (shared command registry)
│   │   └── impl/                       # Implementations
│   │       ├── TimerServiceImpl, LcdServiceImpl, SensorServiceImpl
│   │       ├── AtsStorageServiceImpl (TSDB)
│   │       ├── SdBenchmarkServiceImpl (SD mount/format)
│   │       ├── CommandBridgeImpl, BleServiceImpl (HC-08)
│   │       └── Wifi/Mqtt/Led/Light/SdStorage/IoServiceImpl
│   ├── transport/                      # Network adapters (split from driver/)
│   │   ├── ble/     Hc08Ble.{hpp,cpp}  (BLE 4.0 UART AT)
│   │   ├── wifi/    Esp8266, EspFlasher (Wi-Fi + firmware flasher)
│   │   └── syslog/  SyslogAppender     (Experimental: queues log lines, never sent)
│   ├── driver/                         # Pure HAL drivers
│   │   ├── Ili9341Lcd (FSMC), SdCard (SDIO DMA)
│   │   ├── I2cBus, DhtSensor, Ap3216cSensor, Mpu6050Sensor
│   │   ├── SdFalAdapter (FlashDB FAL)
│   │   └── FatFsFilePort (ArcanaTS file I/O)
│   ├── command/    Commands.hpp        # 8 ICommand classes, header-only
│   ├── view/                           # MVVM UI
│   │   ├── BaseLcdView.hpp             # base class (was: LcdView.hpp)
│   │   ├── ViewManager.hpp             # stack-based view nav
│   │   └── main/                       # Main screen feature folder
│   │       ├── MainView.{hpp,cpp}
│   │       └── MainViewModel.hpp       # was: LcdViewModel.hpp
│   └── core/                           # Board-specific cross-cutting
│       ├── model/  F103Models.hpp, ServiceTypes.hpp
│       └── (Common/ contents: ChaCha20, SystemClock, DeviceKey, Font5x7,
│               AtsAppender, DeviceAppender, KeyStore, EcgBuffer, ...)
├── Core/                               # CubeMX-generated (main.c, FreeRTOS init)
├── Drivers/                            # STM32F1xx HAL
└── Middlewares/                        # FreeRTOS, FatFs (exFAT), FlashDB

Targets/stm32f051c8/Main/               # F051 parallel layout
├── App.cpp                             # entry (was: controller/App.cpp)
├── service/       CounterService, TimerService, TimeDisplayService
└── command/
    ├── CommandDispatcher, CommandRegistry, CommandService (framework)
    ├── codec/     CommandCodec.{hpp,cpp}
    └── commands/  PingCommand, GetCounterCommand (was: impl/)

Shared/                                 # Cross-target library (.cpp auto-globbed)
├── Inc/
│   ├── App.hpp                         # entry-class header
│   ├── core/                           # Cross-cutting infrastructure
│   │   ├── event/      Observable.hpp, EventCodes.hpp
│   │   ├── log/        Log.hpp (LOG_I/W/E/F macros)
│   │   ├── model/      Models.hpp, ota_header.h
│   │   ├── validation/ Crc16.hpp, Crc32.hpp
│   │   └── types/      types.h
│   ├── command/                        # Command pattern (cross-target)
│   │   ├── ICommand.hpp, CommandTypes.hpp
│   │   ├── codec/      FrameCodec, FrameAssembler, *.pb.h, .proto
│   │   └── security/   CryptoEngine, KeyExchangeManager, Sha256
│   ├── db/arcanats/ats/                # ArcanaTS DB engine
│   │   └── ArcanaTsDb, Schema, Types, ICipher, IFilePort, IMutex
│   ├── view/                           # Display widget framework
│   │   └── IDisplay, Widget, FormWidgets, DialogWidgets, BitmapButton, ...
│   ├── mbedtls/, nanopb/               # 3rd-party (untouched)
│   └── uECC.h, uECC_vli.h              # 3rd-party P-256 ECDH
└── Src/                                # .cpp mirror of Inc/ layered dirs
    ├── core/event/Observable.cpp
    ├── command/{codec,security}/*
    ├── db/arcanats/ats/ArcanaTsDb.cpp
    ├── mbedtls/, nanopb/               # 3rd-party
    └── uECC.c + *.inc                  # 3rd-party
```

---

## Features

### F103 Dashboard

| Feature | Detail |
|---------|--------|
| **Display Abstraction** | IDisplay interface, Adapter pattern, feature-flagged Widget system |
| **Toast Overlay** | Centered repaint-on-top, auto-dismiss with full screen rebuild |
| **LCD Dashboard** | Temperature, SD stats, MQTT status (ViewModel dirty), ECG waveform, clock |
| **ECG Waveform** | 250Hz sweep display, synthetic Lead II, 8px margin scaling |
| **SD Storage** | exFAT, auto-format on corruption |
| **ArcanaTS** | Daily .ats rotation, device.ats lifecycle, ChaCha20 encrypted |
| **SDIO Recovery** | Reactive SDIO reinit + retry on disk error; one proactive reinit before DB recovery |
| **Event-Driven LCD** | xTaskNotify render (no timer polling), dirty flag optimization |
| **BLE 4.0** | HC-08 transparent UART, ChaCha20 encrypted sensor push (sid=0x20) + FrameCodec commands |
| **Frame Reassembly** | FrameAssembler state machine handles BLE MTU=20 fragmentation + concatenation |
| **CommandBridge** | RX queue + bridge task — BLE + MQTT share one command registry + crypto path, 9 commands |
| **NTP Clock** | ESP8266 UDP NTP, RTC restore from device.ats on boot |

### Security Architecture

```
Device                                    Server
  │                                         │
  │ fleet_master (flash)                    │ COMPANY_PRIV (env var)
  │   → device_key (TOFU + session auth)   │
  │                                         │
  │ ═══ Registration (HTTPS, one round-trip) ═══
  │                                         │
  │ uECC P-256 keypair (ephemeral)          │ Derive server_priv from COMPANY_PRIV
  │ POST: device_id + device_key + dev_pub  │ ECDH: shared = srv_priv × dev_pub
  │   ←── srv_pub + ECDSA sig + mqtt creds  │ comm_key = HKDF(shared)
  │ ECDH: shared = dev_priv × srv_pub       │ Store device_pub + count in DB
  │ comm_key = HKDF(shared)                 │
  │ Discard dev_priv (PFS)                  │
  │                                         │
  │ ═══ Communication (no daemon needed) ═══
  │                                         │
  │ MQTT sensor: ChaCha20(comm_key)         │ Client: query DB → derive comm_key
  │ Commands (BLE, MQTT): key exchange,     │ Client: needs the device_key
  │   then ChaCha20+HMAC(session key)       │
```

| Layer | Protection |
|-------|-----------|
| Transport | TLS/SSL (MQTT 8883, HTTPS registration, OTA, upload) — the OTA download is tested on the host, but nothing on the device starts one yet; ESP8266 `AT+CIPSTART="SSL"` does **not** verify the server certificate; registration authenticity comes from the ECDSA check below |
| Sensor data | ChaCha20 + comm_key (rotates on re-register), encrypted but not authenticated |
| Commands | ChaCha20 + HMAC-SHA256 + session key (BLE and MQTT share identical path) |
| Command access | Session gate — no command runs before an ECDH key exchange, on BLE and MQTT alike |
| Key exchange | ECDH P-256 via micro-ecc (BLE/MQTT session path has no mbedtls; registration HKDF/HMAC uses mbedtls md+sha256) |
| Server auth | ECDSA signature on server_pub (company private key), verified on-device with `uECC_verify`; bad signature rejects registration |
| Device key of an unprovisioned board | Derived from a **public placeholder** in the source (`DeviceKey.hpp`) and the UID. Write your own fleet master to the KeyStore flash pages before you ship (layout in `KeyStore.hpp`; this repo has no tool that writes them). Until then the board shows "NOT PROVISIONED" and logs a warning |
| Key storage | Device: flash KeyStore (A/B key pages, CRC-32 checked). RDP Level 1 must be set at provisioning — this repo does not set it |
| Logging | Structured LOG_* macros → Serial + ATS file + Syslog (Syslog is **Experimental**: lines are queued but not sent, because the ESP8266 link is in use by MQTT) |

### F103 Build Output

Measured 2026-12-10 with `arm-none-eabi-size` from `Dockerfile.ci` (Release, CI placeholder credentials):

```
   text    data     bss     dec     hex  filename
 196668    1628   54032  252328   3d9a8  arcana-f103.elf
```

| Resource | Used | Total | % |
|----------|------|-------|---|
| Flash (text+data) | 194KB | 512KB | 38% |
| RAM (bss+data) | 54KB | 64KB | 85% |

---

## Quality & CI/CD

### SonarQube Metrics

| Metric | Value |
|--------|-------|
| **Coverage** | 68.2% lines / 76.7% functions — lcov over all instrumented sources, `Dockerfile.test`, measured 2026-12-28 |

Bugs / vulnerabilities / code smells / duplication are reported per build on the SonarQube dashboard (CI only); no fixed numbers are claimed here.

### Test Suite

44 test executables (ctest, 44/44 passing on 2026-12-26), Google Test v1.14.0, all running on host (x86/ARM64):

| Test | Covers |
|------|--------|
| test_crc16 | CRC-16/KERMIT (FrameCodec wire protocol) |
| test_crc32 | CRC-32 IEEE 802.3 (ArcanaTS / OTA) |
| test_frame_codec | Frame encode/decode, magic, CRC validation |
| test_frame_assembler | BLE MTU reassembly state machine |
| test_command_codec | Binary command request/response serialization |
| test_registry | Command registration, lookup, capacity |
| test_models | Model base class, TimerModel, CounterModel |
| test_services | CounterService, TimeDisplayService |
| test_dispatcher | CommandDispatcher sync/async, CommandService |
| test_commands | PingCommand, GetCounterCommand |
| test_timer_service | FreeRTOS timer mock, Observable publish |
| test_log | ArcanaLog Logger: ring buffer, appenders, level filtering, ISR path |
| test_ota_header | OTA metadata struct layout, flash constants |
| test_observable | Observable subscribe/unsubscribe/notify, publish variants, Dispatcher |
| test_hw_random | Random bytes: health check of the noise source, sensor nonces across restarts |
| test_observable_errors | Queue-null + queue-full error paths, mock-captured lambda dispatch |

### CI/CD Pipeline

```
git push → Jenkins (Docker) → Build (F051+F103) → GTest → lcov → SonarQube
```

- **Build**: Docker multi-target ARM cross-compile (gcc-arm-none-eabi)
- **Test**: GTest on gcc:16, coverage via `--coverage` + lcov
- **Analysis**: sonar-scanner-cli → SonarQube (Cobertura XML)
- **Coverage strategy**: Mock FreeRTOS stubs, controllable queue behavior, mock-captured DispatchItem for RTOS callback lambda coverage

---

## Build

### Prerequisites

- [STM32CubeIDE](https://www.st.com/en/development-tools/stm32cubeide.html) 1.13+
- ARM GNU Toolchain 13.3
- CMake and Make (command line build)
- OpenOCD 0.12+ (for command-line flash)

### Command Line

```bash
# Once: your Wi-Fi and server settings (not in git)
cp Targets/stm32f103ze/Main/core/Credentials.hpp.template \
   Targets/stm32f103ze/Main/core/Credentials.hpp

# Build both targets; arm-none-eabi-gcc must be on the PATH
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# Flash
openocd -f interface/cmsis-dap.cfg -c "transport select swd" \
  -f target/stm32f1x.cfg -c "program build/arcana-f103.elf verify reset exit"

# Monitor serial
python3 read_serial.py    # /dev/tty.usbserial-1120 @ 115200
```

### CubeIDE

1. File → Import → Existing Projects into Workspace
2. Select `Targets/stm32f103ze/`
3. Build: Ctrl+B
4. Flash: F11 (Debug)

---

## Pros & Cons

### Restructure Trade-offs (2026-04-24)

Pros and cons of collapsing `Services/Controller + Service + Driver + View + ViewModel + Common`
into `Main/{service, transport, driver, view, core, command}` — ranked by impact.

**Pros** (most valuable first):

| # | Pro | Why it matters |
|---|-----|----------------|
| 1 | **Cross-platform navigational parity** | ESP32 `main/` ↔ STM32 `Main/` ↔ Android `app/src/main/`. Devs switching repos find the same tree shape — services, transports, views, core all in the same relative positions. |
| 2 | **Feature folders for views** | `view/main/{MainView, MainViewModel}` co-locates screen + its VM. Future `view/setting/`, `view/history/` slot in identically. Scales to N screens without renaming patterns. |
| 3 | **Transport layer explicit** | `transport/{ble, wifi, syslog}` separates network adapters (HC-08, ESP8266 AT-command drivers, log over UDP, not sent yet) from pure HAL (`driver/`). Clearer when a change touches "how we talk to the network" vs "how we talk to silicon". |
| 4 | **Interface vs implementation split** | `service/` holds contracts, `service/impl/` holds implementations. Review diff obviously touches one or the other — contract changes get more scrutiny. |
| 5 | **`Shared/Inc` becomes scannable** | Previously ~15 files flat at `Shared/Inc/`. Now `core/{event,log,model,validation,types}` + `command/{codec,security}` + `db/arcanats/ats` + `view/`. Scoped `-I` paths; bare-leaf includes still work. |
| 6 | **Role-descriptive names** | `F103App.cpp` → `App.cpp`; `Controller` → `AppContainer`; `LcdView` → `BaseLcdView`; `LcdViewModel` → `MainViewModel`. Names describe what things *are*, not what target or legacy layer they came from. |
| 7 | **Easier service addition** | Drop `XxxService.hpp` in `service/`, `XxxServiceImpl.{hpp,cpp}` in `service/impl/`. CMake `GLOB_RECURSE` + `-I${ROOT}/service/impl` pick it up; no CMake edit. |
| 8 | **Binary-stable refactor** | F051 text 23296 → 23300 (+4B alignment), F103 text 225348 → 225344 (−4B alignment). Zero behavior drift; purely organizational. |

**Cons** (most annoying first):

| # | Con | Mitigation |
|---|-----|------------|
| 1 | **Mixed case within one tree** | `Main/` PascalCase (ST convention) vs `main/view/main/` lowercase feature folder. Slightly confusing at first read. | Documented: top-level follows ST, layers follow Android/ESP32 convention. |
| 2 | **CubeIDE needs manual Clean on sync** | `.cproject` `-I` paths updated, but CubeIDE caches `subdir.mk` under `Debug/`. One-time `Project > Clean` required after pulling this change. | Noted in commit message; `Debug/` is `.gitignore`'d and regenerates. |
| 3 | **~20 `-I` paths per `.cproject` config** | Was ~10. Four build configs × two languages × two targets = many lines. | Bare-leaf `#include "X.hpp"` still works; no source churn. Python script in commit history rewrites blocks safely. |
| 4 | **15+ path vars in `Tests/CMakeLists.txt`** | `F103_SVC_ROOT`, `F103_TRANSPORT_BLE`, `SHARED_CORE_EVENT`, etc. More moving parts per new test. | `COMMON_INCS` captures all Shared/Inc subdirs so most tests only need `${COMMON_INCS}` + one target-specific folder. |
| 5 | **CubeMX `.ioc` regen risk** | Re-running CubeMX writes `Core/Src/main.c` which still calls `App_Init/App_Run` — those are now in `Main/App.cpp` (was `Services/Controller/F103App.cpp`). Link still works via `GLOB_RECURSE "Main/*.cpp"`. | If CubeMX ever renames the hooks, re-point `Main/App.cpp`. Covered by `test_app_entry` host-side. |
| 6 | **Divergence from ESP32 exact casing** | ESP32 `main/`, STM32 `Main/`. Cross-repo `grep -r main/` won't match both literally. | Explicit trade accepted for STM32-local consistency (siblings are PascalCase). Semantics identical. |
| 7 | **More config surface per rename** | A single tree rename now touches `CMakeLists.txt` + `Tests/CMakeLists.txt` + 2×`.cproject` (4 configs each) + `sonar-project.properties`. | Fewer renames expected now that the target shape is set. Python/perl one-liners handle bulk edits. |

Firmware was rebuilt clean between every phase; all 42 host tests stayed green end-to-end.

### Architecture Strengths

| Strength | Detail |
|----------|--------|
| **Correct MVVM direction** | View → ViewModel → Service, Service never touches View |
| **Role-based directories** | Consistent with arcana-android / arcana-ios projects |
| **Event-driven render** | Zero polling, xTaskNotify wakes render task on data change |
| **Observable pub/sub** | Type-safe, dual priority, ISR-safe, async dispatch |
| **AppContainer wiring** | Explicit wireServices() + wireViews() in `Main/AppContainer.cpp` — all bindings visible |
| **SD self-healing** | Auto-format corrupt FS, 3 retries with SDIO HAL reinit |
| **SDIO proactive reinit** | Every 200 polling writes prevents bus degradation |
| **Resilient SD writes** | ArcanaTS + periodic flush + SDIO recovery (1kHz is the design target, not measured in CI) |
| **Display Abstraction** | IDisplay interface + Adapter — swap LCD hardware without changing Views |
| **Feature-flagged Widgets** | 9 headers, compile-time on/off — zero Flash/RAM when disabled |
| **Toast repaint-on-top** | Correct tradeoff for ILI9341 without framebuffer (150KB > 64KB RAM) |
| **MQTT via ViewModel dirty** | Single render task writes LCD — eliminates FSMC race condition |
| **Cross-platform ArcanaTS** | PAL interfaces work on STM32/ESP32/Linux |
| **Shared CommandBridge** | RX queue decouples the transports; bridgeTask processes and sends the response itself |
| **BLE frame reassembly** | Ring buffer (ISR) → FrameAssembler (task) → submitFrame — lock-free pipeline |
| **BLE sensor push encrypted** | 1Hz ChaCha20+FrameCodec (sid=0x20) via HC-08, decoded by ble-sensor-monitor.js |
| **Unified BLE/MQTT crypto** | Zero mbedtls — uECC+ChaCha20+HMAC-SHA256, 41B/session, same path for both transports |
| **ECG decoupled (EcgSampleCallback)** | AtsStorageService → callback → Controller → View, no cross-layer import |
| **Static allocation** | No malloc, predictable memory, no fragmentation |
| **Registration-embedded ECDH** | Key exchange in one HTTP round-trip, no runtime daemon needed |
| **Random numbers** | The F103 has no hardware generator. `HwRandom` hashes 1024 ADC noise samples per request and refuses to give a key if the noise stands still; it is not a certified generator, and the noise has not been measured on a board |
| **Forward secrecy of command sessions** | Both sides use a fresh key pair per session. This does not hold for the registration comm_key: the server derives its key pair from COMPANY_PRIV |
| **DB has zero secrets** | Only device_pub + count stored; comm_key derived on-the-fly from COMPANY_PRIV |
| **Command session gate** | No command runs before an ECDH key exchange (same entry point for BLE and MQTT) |
| **Structured logging** | All 111 printf migrated to LOG_* event codes — flows to Serial and the ATS file (Syslog: not sent yet) |
| **TLS everywhere** | MQTT, registration and upload use SSL/TLS; so does the OTA download, which nothing starts yet |
| **micro-ecc (uECC)** | Lightweight P-256 ECDH (~600B stack vs mbedtls ~1.5KB) — fits in MQTT task |

### Known Limitations

| Limitation | Impact | Mitigation Path |
|------------|--------|-----------------|
| **ViewModel has FreeRTOS deps** | Not pure platform-independent | Extract callbacks to adapter layer |
| **LcdService nearly empty** | Only initHAL + getLcd, could merge into Driver | Keep for interface consistency |
| **subdir.mk manual sync** | CubeIDE regenerates with old paths on .ioc change | Fixed in .cproject, auto-correct via sed |
| **F103 services not unit-tested** | F103 drivers/services depend on HAL, tested on-board | Expand mock HAL for host-side testing |
| ~~**ECG tightly coupled**~~ | ~~AtsStorageService knows about MainView~~ | **RESOLVED** — EcgSampleCallback (aa89b72) |
| **Header-only ViewModel** | Large header with Observable + FreeRTOS includes | Split to .hpp/.cpp if compile time grows |
| **Single View** | Only MainView, no navigation | ViewManager ready, add SettingsView when needed |
| **MutexDisplay disabled** | g_display not thread-safe (88B RAM cost) | Enable when RAM budget allows |
| **Toast repaint overhead** | Redraws every render cycle while active | Acceptable for small rect (~200x30px) |
| **Hardcoded 240px** | Toast/StatusLine assume 240 width | Parameterize from IDisplay::width() |
| **COMPANY_PRIV is single root secret** | If leaked + DB breached = all devices compromised | HSM / multi-key per customer / monitoring |
| **comm_key lifetime** | Valid until re-register (no auto-expiry) | Add expires_in enforcement + periodic re-register |
| **Non-standard protocol** | Custom ECDH+ECDSA+ChaCha20, not OAuth/mTLS/X.509 | Document thoroughly, security audit |
| **Syslog UDP unencrypted** | Not sent at the moment. Once it is: event codes only (no params), but visible | Migrate to MQTT publish or TLS syslog |

### Risk Mitigation

| Risk | Mitigation | Status |
|------|------------|--------|
| SD card corruption | f_mount + f_getfree validation → auto f_mkfs | Done |
| SDIO bus degradation | Proactive reinit every 200 writes | Done |
| Queue overflow | Error callback + overflow stats | Done |
| Power loss data loss | ArcanaTS atomic commit + CRC-32 | Done |
| Memory fragmentation | 100% static allocation | By design |
| LCD tearing | Mutex + dirty flag (only redraw changed) | Done |
| LCD race condition | All LCD writes via single render task (ViewModel dirty) | Done |
| Toast dismiss artifacts | onEnter() + dirty=0xFF full rebuild on expire | Done |

---

## Architecture Score

Scores reassessed 2026-04-24 after the Services → Main layered restructure and
a re-audit of Thread Safety (bumped after recognizing the single-writer
render-task discipline is effectively race-free in practice; the MutexDisplay
penalty was over-weighted). Other dimensions untouched by the rename.

| Dimension | Score | Δ | Notes |
|-----------|-------|---|-------|
| **Abstraction** | 9/10 | — | IDisplay interface, Adapter pattern, feature flags — View code never sees hardware |
| **Resource Efficiency** | 9/10 | — | +1.6KB Flash, +16B RAM for full abstraction. gc-sections strips unused widgets. Restructure is binary-neutral (±4B alignment noise) |
| **Extensibility** | 9/10 | **+1** | Feature-folder views (`view/main/`, future `view/setting/`, `view/history/`), `service/` + `service/impl/` split, `transport/` pulls network adapters out of HAL. New screens/services/transports slot in without pattern changes |
| **Cross-Platform** | 9/10 | **+1** | `Shared/Inc/{core,command,db,view}/` layered identically across STM32 targets. `Main/` shape mirrors ESP32 `main/` and Android `app/src/main/` — same service/transport/view/core vocabulary in every repo |
| **Thread Safety** | 8/10 | **+1** | All LCD writes serialize through a single render task (ViewModel dirty); I2C/UART/SDIO each have a dedicated bus mutex or owner task; Observable dispatcher is ISR-safe with dual-priority queues; 100% static allocation. Penalty: MutexDisplay disabled (88B RAM saved) so ad-hoc `g_display` callers (statusLine, headerBar) rely on render-task convergence rather than explicit locking |
| **Compositing** | 5/10 | — | Hardware ceiling on F103: no LTDC, no DMA2D, 64KB RAM can't fit a 150KB framebuffer. Repaint-on-top is the only option; Toast dismiss triggers full MainView rebuild (no restore buffer). Same architecture on STM32H7+LTDC+DMA2D would score ~9 |
| **Code Organization** | 9/10 | **NEW** | Layered by role (service, transport, driver, view, core, command), interface-first (`service/` + `service/impl/`), feature-folder views. Shared `Inc/` no longer flat — `core/ command/ db/ view/` are scannable. See [Restructure Trade-offs](#restructure-trade-offs-2026-04-24) |
| **Overall** | **8.3/10** | +0.5 | Average of 7 dimensions. Solid embedded architecture within severe HW constraints (64KB RAM, FSMC direct-write); correct tradeoffs for ILI9341 without LTDC. Compositing score is HW-bound, not an implementation gap |

**Key architectural decisions:**
- **Layered by role** (`service/`, `transport/`, `driver/`, `view/`, `core/`) — same shape on STM32/ESP32/Android, moving between repos is free
- **Repaint-on-top** over framebuffer — 150KB framebuffer impossible on 64KB RAM
- **Feature flags** over ifdef spaghetti — `DisplayConfig.hpp` controls what compiles
- **ViewModel dirty** over direct LCD writes — eliminates race conditions
- **Toast in render task** over separate timer — single writer = no FSMC conflicts

---

## Roadmap

- [x] Observable Pattern + Command Pattern + Wire Protocol (F051)
- [x] Multi-target mono-repo (F051 + F103)
- [x] 3.2" LCD MVVM dashboard with ECG waveform
- [x] ArcanaTS v2 time-series database (ChaCha20)
- [x] SD card auto-format + SDIO self-healing
- [x] Role-based MVVM directory structure
- [x] Proper MVVM wiring (View → ViewModel → Service)
- [x] HC-08 BLE 4.0 driver + sensor JSON streaming
- [x] Shared CommandBridge (BLE + MQTT use same commands)
- [x] BLE frame reassembly + ring buffer + RX queue architecture
- [x] 9 registered commands (System/Device/Sensor clusters)
- [x] Display Abstraction Layer (IDisplay, Adapter, Widgets, Toast, ViewManager)
- [x] MQTT status via ViewModel dirty (eliminates LCD race condition)
- [x] ArcanaTS partial block encryption fix
- [x] Migrate all printf → ArcanaLog structured event codes (111 → 0)
- [x] Command session gate (ECDH required before any command, BLE and MQTT)
- [x] TLS for upload and registration, and in the OTA download code (nothing starts an OTA yet)
- [x] Registration-embedded ECDH key exchange (micro-ecc uECC P-256)
- [x] ECDSA server authentication (company private key signing, verified on-device)
- [x] Server device_token table (key rotation on re-register)
- [x] Syslog lines carry event codes only, no params (not sent yet)
- [x] ECG decoupled via EcgSampleCallback (Service → callback → Controller → View)
- [x] BLE sensor push encrypted (ChaCha20 FrameCodec sid=0x20, replaces plain JSON)
- [x] Unified BLE/MQTT crypto (no mbedtls on the session path — uECC+ChaCha20+HMAC-SHA256)
- [x] Node.js BLE test tools (ble-cmd-test, ble-sensor-monitor)
- [x] Upgrade C++ standard to C++20
- [ ] Enable MutexDisplay (needs RAM optimization elsewhere)
- [ ] arcana-android BLE integration (sensor dashboard)
- [ ] Real ADS1298 SPI ECG (replace synthetic LUT)
- [ ] ECG Observable on AtsStorageService.output (full pub/sub decoupling)
- [ ] SettingsView / ChartView (multi-view navigation with ViewManager)
- [ ] XPT2046 touch driver + GestureDetector
- [x] Host-side unit tests (44 suites, 68.2% lcov line coverage on 2026-12-28, Jenkins CI/CD + SonarQube)
- [ ] BLE baud upgrade (9600 → 115200 for ECG streaming)
- [ ] Multi-key COMPANY_PRIV (per-customer isolation)
- [ ] comm_key auto-expiry + periodic re-register

---

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.

---

<p align="center">
  Made with embedded passion for medical-grade IoT
</p>
