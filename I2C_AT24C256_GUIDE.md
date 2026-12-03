# ESP32-S3 Zephyr RTOS - I2C & AT24C256 EEPROM 연동 가이드

ESP32-S3-WROOM-1 (N16R8) 보드에 외부 **AT24C256 (32KB I2C EEPROM)** 를 연결하고, Zephyr RTOS 환경에서 I2C 통신 및 읽기/쓰기 검증을 수행하기 위한 핀 정의, 코드 수정 내역, CLI 사용법을 정리한 문서입니다.

---

## 1. 하드웨어 핀 연결 정의

### 1.1 전원 연결 (주의: 3.3V 전용)
| AT24C256 핀 | ESP32-S3 외부 단자 | 비고 |
| :--- | :--- | :--- |
| **VCC** | **3V3** (3.3V) | **5V 연결 금지** (ESP32-S3 GPIO는 5V-tolerant가 아님) |
| **GND** | **GND** | 보드 헤더의 아무 GND 핀 |

### 1.2 I2C 신호선 연결 (`i2c0` 기본 포트)
Zephyr의 `esp32s3_devkitm` 기본 핀맵(`esp32s3_devkitm-pinctrl.dtsi`)에 정의된 **I2C0** 핀을 사용합니다.

| AT24C256 핀 | ESP32-S3 외부 단자 | Zephyr DeviceTree (`i2c0_default`) |
| :--- | :--- | :--- |
| **SDA** | **GPIO 1** (`IO1`) | `I2C0_SDA_GPIO1` (`bias-pull-up`, `drive-open-drain`) |
| **SCL** | **GPIO 2** (`IO2`) | `I2C0_SCL_GPIO2` (`bias-pull-up`, `drive-open-drain`) |

*(참고: `i2c1_default` 기본 핀은 **SDA = GPIO 4**, **SCL = GPIO 5**로 정의되어 있습니다.)*

### 1.3 기타 핀 & 주의사항
- **A0, A1, A2** (주소 핀): 모두 **GND** 연결 시 I2C 슬레이브 주소는 **`0x50`**
- **WP** (Write Protect): **GND** 연결 (쓰기 허용; `3V3` 연결 시 쓰기 금지)
- **풀업 저항**: 모듈 형태는 보통 내장되어 있으며, 단품 IC인 경우 SDA/SCL에 4.7kΩ 외부 풀업 저항 권장
- **연결 피해야 할 핀**:
  - `GPIO 0`: BOOT 버튼
  - `GPIO 43, 44`: UART0 시리얼 콘솔(TX/RX)
  - `GPIO 48`: 온보드 WS2812 RGB LED (`esp32s3_devkitm.overlay`에서 SPI3 MOSI로 사용 중)
  - `GPIO 26~37`: N16R8 모델의 Flash / Octal PSRAM과 연결되어 사용 불가

---

## 2. 설정 및 코드 수정 과정

### 2.1 DeviceTree Overlay 수정 (`boards/esp32s3_devkitm.overlay`)
- `aliases`에 `eeprom-0 = &eeprom0;` 추가
- `&i2c0` 활성화(`status = "okay"`, `I2C_BITRATE_STANDARD` 100kHz) 및 AT24C256 스펙에 맞는 `atmel,at24` 자식 노드 추가:
  - `reg = <0x50>` (I2C 주소)
  - `size = <DT_SIZE_K(32)>` (256 Kbit = 32 KB = 32,768 bytes)
  - `pagesize = <64>` (AT24C256 페이지 크기 64 bytes)
  - `address-width = <16>` (16-bit 메모리 주소 지정)
  - `timeout = <5>` (쓰기 사이클 대기 시간 5 ms)

### 2.2 Kconfig 수정 (`prj.conf`)
- I2C 및 EEPROM 드라이버 활성화:
  ```ini
  # 8. I2C & AT24C256 EEPROM
  CONFIG_I2C=y
  CONFIG_I2C_LOG_LEVEL_OFF=y
  CONFIG_EEPROM=y
  ```
  *(참고: `DT_HAS_ATMEL_AT24_ENABLED`가 활성화되면 `CONFIG_EEPROM_AT24`는 기본값 `y`로 자동 선택됩니다. 또한 `scan` 및 쓰기 ACK 폴링 시 발생하는 NACK마다 `<err> i2c_esp32: I2C transfer error: -14` 로그가 콘솔에 출력되는 것을 방지하기 위해 `CONFIG_I2C_LOG_LEVEL_OFF=y`를 설정했습니다.)*
- **DRAM 세그먼트 크기 튜닝**:
  - 초기 빌드 시 기본 `I2C_SHELL` / `EEPROM_SHELL` 포함 상태에서 `dram0_0_seg`가 2,504 bytes 초과(overflow) 발생
  - 불필요한 기본 쉘 옵션 대신 커스텀 `app eeprom` CLI를 사용하고, `CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE`를 `28672` → `20480`으로 조정하여 DRAM 사용량 `98.19%` (314,712 B / 313 KB)로 안정화

### 2.3 CLI 명령어 추가 (`src/main.c`)
- `<zephyr/drivers/i2c.h>`, `<zephyr/drivers/eeprom.h>` 헤더 추가
- `cmd_app_eeprom()` 함수 구현 및 `sub_app` 서브커맨드(`app eeprom`) 등록

---

## 3. CLI 명령어 사용법 (`115200 bps`)

| 명령어 | 기능 | 사용 예시 |
| :--- | :--- | :--- |
| `app eeprom scan` | I2C0 버스(`0x03`~`0x77`) 장치 주소 스캔 | `app eeprom scan` |
| `app eeprom info` | AT24C256 드라이버 준비 상태, 버스, 용량 출력 | `app eeprom info` |
| `app eeprom test [offset]` | 테스트 문자열 기록 후 재읽기 비교 검증 | `app eeprom test` |
| `app eeprom write <offset> <text>` | 지정 오프셋에 문자열 기록 | `app eeprom write 0x0020 Hello_EEPROM` |
| `app eeprom read <offset> [len]` | 지정 오프셋부터 Hex/ASCII 덤프 (최대 256B) | `app eeprom read 0 32` |

---

## 4. 실제 하드웨어(`COM3`) 검증 결과

빌드 후 `COM3`로 플래싱하여 테스트한 실제 시리얼 출력 결과입니다:

```text
zephyr-esp32s3:~$ app eeprom scan
[I2C0] Scanning (SDA=GPIO1, SCL=GPIO2)...
  -> Found I2C device at 0x50
  -> Found I2C device at 0x58
[I2C0] Scan complete (2 device(s) found).

zephyr-esp32s3:~$ app eeprom info
================ AT24C256 I2C EEPROM ================
  Device Name  : eeprom@50 (Ready)
  I2C Bus      : i2c@60013000 (SDA=GPIO1, SCL=GPIO2)
  I2C Address  : 0x50 (16-bit addressing, 64B page)
  Total Size   : 32768 bytes (32 KB)
=====================================================

zephyr-esp32s3:~$ app eeprom test
[EEPROM] Writing 'AT24C256_ZEPHYR_OK_2026' (24 bytes) at offset 0x0000...
[OK] Readback matched: 'AT24C256_ZEPHYR_OK_2026'

zephyr-esp32s3:~$ app eeprom read 0 32
[EEPROM] Read 32 bytes from 0x0000:
00000000: 41 54 32 34 43 32 35 36  5f 5a 45 50 48 59 52 5f |AT24C256 _ZEPHYR_|
00000010: 4f 4b 5f 32 30 32 36 00  ff ff ff ff ff ff ff ff |OK_2026. ........|
```

> **참고**: `scan` 또는 `write` 수행 시 콘솔에 `<err> i2c_esp32: I2C transfer error: -14` 로그가 출력될 수 있습니다. 이는 빈 I2C 주소 탐색 시의 NACK 또는 AT24C256 내부 쓰기 사이클(5ms) 중 ACK 폴링 과정에서 발생하는 정상 응답입니다.
