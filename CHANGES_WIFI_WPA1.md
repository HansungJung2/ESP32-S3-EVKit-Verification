# Wi-Fi WPA1(WPA-PSK) 접속 지원 변경 내역

대상 브랜치: `branch_zephyr` (Zephyr v3.7.0, ESP32-S3)

## 배경

- 테스트 AP `rmsmgr_2.4`는 WPA1(WPA-PSK) 전용입니다.
- 기존 `app wifi connect`는 `wifi connect` 셸 명령을 문자열로 만들어 실행했습니다. 이 경로로는 WPA1을 지정할 수 없었습니다.
- Zephyr ESP32 Wi-Fi 드라이버는 PSK 접속 시 `threshold.authmode`를 `WIFI_AUTH_WPA2_PSK`로 고정합니다. 그래서 WPA1 AP가 스캔 대상에서 제외되고 reason 201(AP Not Found)로 실패했습니다.

## 1. 프로젝트 변경 (`src/main.c`, 이 커밋에 포함)

`cmd_app_wifi`의 `connect` 하위 명령:

- 셸 명령 문자열 대신 `net_mgmt(NET_REQUEST_WIFI_CONNECT, ...)`를 직접 호출합니다.
- 사용법: `app wifi connect <ssid> [password] [key_mgmt]`
  - 비밀번호 없음: `WIFI_SECURITY_TYPE_NONE`
  - 비밀번호만 지정: `WIFI_SECURITY_TYPE_PSK` (기본값)
  - `key_mgmt`: `enum wifi_security_type` 값을 숫자로 직접 지정
- `channel = WIFI_CHANNEL_ANY`, `timeout = SYS_FOREVER_MS`
- 요청 실패 시 `[Wi-Fi] Connection request failed: <ret>`를 출력합니다.

## 2. Zephyr 워크스페이스 로컬 패치 (`D:/zephyrproject`, 이 저장소에 포함되지 않음)

빌드 PC의 west 워크스페이스에 직접 적용한 수정입니다. `west update` 실행이나 새 PC 환경에서는 다시 적용해야 합니다.

### zephyr/drivers/wifi/esp32/src/esp_wifi_drv.c

- `WIFI_SECURITY_TYPE_PSK`와 `WIFI_SECURITY_TYPE_WPA_PSK`에서 `sta.threshold.authmode = WIFI_AUTH_WPA_PSK`를 사용합니다(기존 `WIFI_AUTH_WPA2_PSK`). WPA1/WPA2 AP 모두 접속할 수 있습니다.
- 초기화 시 국가 코드를 KR(채널 1~13, `WIFI_COUNTRY_POLICY_MANUAL`)로 설정합니다.
- `esp_wifi_set_storage(WIFI_STORAGE_RAM)`: Flash(NVS)에 남은 이전 Wi-Fi 설정이 간섭하지 않게 합니다.
- 연결 해제 이벤트의 reason 코드를 `printk`로 출력합니다.
  - 2/15/202/204: 인증·비밀번호 오류
  - 201: AP Not Found
  - 205: Connection Failed

### modules/hal/espressif/zephyr/esp32s3/src/wifi/esp_wifi_adapter.c

- `wifi_malloc`/`wifi_calloc` 실패 로그에 요청 크기를 출력합니다(힙 부족 진단용).

### 빌드 환경 수정 (Windows)

- `zephyr/arch/xtensa/core/CMakeLists.txt`: `core-isa.h` 전처리에 `hal_espressif/components/xtensa/<SOC_SERIES>/include` include 경로를 추가했습니다.
- `zephyr/cmake/modules/FindZephyr-sdk.cmake`: `ZEPHYR_TOOLCHAIN_VARIANT`가 비어 있으면 `STREQUAL`이 실패하므로 변수를 따옴표로 감쌌습니다.

## 빌드 / 플래시 (Windows PC)

```
west build -b esp32s3_devkitm/esp32s3/procpu -d D:/zephyr_build D:/ESP32-S3-Zephyr
python -m esptool --chip esp32s3 --port COM3 write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 D:/zephyr_build/zephyr/zephyr.bin
```

`west flash`는 이 PC에서 esptool 경로 문제로 실패하므로 esptool을 직접 사용합니다.

## 사용 예

```
app wifi scan
app wifi connect rmsmgr_2.4 <password>
app wifi status
```
