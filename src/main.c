/*
 * Copyright (c) 2026
 * Zephyr RTOS Full-Stack Verification Firmware for ESP32-S3 (N16R8)
 *
 * Implements:
 * 1. 128KB Non-Volatile Flash MMAP Storage via Hardware MMU (spi_flash_mmap)
 * 2. Web Server File/Firmware OTA Upload & Real-time Hex Dump Viewer
 * 3. WS2812B RGB LED (GPIO 48 via SPI3 Driver & DeviceTree)
 * 4. Wi-Fi 4 (802.11 b/g/n) with Zephyr L2 Shell (wifi scan, wifi connect)
 * 5. BLE 5.0 Nordic UART Service (NUS) Wireless CLI
 * 6. MCUboot Dual-Slot OTA Diagnostics
 * 7. Multi-threaded Kernel (Heartbeat, Worker, Web Server, LED animation)
 * 8. Interactive Serial Shell CLI (app mmap, app ota, app led, app rgb, etc.)
 */

#include <zephyr/kernel.h>
#include <zephyr/version.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/eeprom.h>
#include <zephyr/shell/shell.h>
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <esp_flash.h>

/* Networking & Sockets */
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/socket.h>

/* Bluetooth BLE & NUS */
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/services/nus.h>

#include "mmap_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ── 1. WS2812 RGB LED (GPIO 48 via SPI3) ────────────────────────── */
#define STRIP_NODE DT_ALIAS(led_strip)

#if DT_NODE_HAS_STATUS(STRIP_NODE, okay)
static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
#define STRIP_NUM_PIXELS 1
static struct led_rgb pixels[STRIP_NUM_PIXELS];
#define SPI_MON_FREQ_HZ    DT_PROP(STRIP_NODE, spi_max_frequency)
#define SPI_MON_ONE_FRAME  DT_PROP(STRIP_NODE, spi_one_frame)
#define SPI_MON_ZERO_FRAME DT_PROP(STRIP_NODE, spi_zero_frame)
#else
#define SPI_MON_FREQ_HZ    0
#define SPI_MON_ONE_FRAME  0
#define SPI_MON_ZERO_FRAME 0
#endif


/* SPI3 transfer monitor, used by the web waveform viewer */
struct spi_monitor {
    uint32_t xfer_count;
    uint32_t err_count;
    int last_ret;
    uint32_t last_ms;
    uint32_t last_dur_us;
    uint8_t grb[3];
};

struct spi_xfer_rec {
    uint32_t seq;
    uint32_t t_ms;
    uint16_t dur_us;
    int16_t ret;
    uint8_t grb[3];
};

#define SPI_HIST_LEN   96
#define SPI_STREAM_MAX 64

static struct spi_monitor s_spi_mon;
static struct k_spinlock s_spi_mon_lock;
static struct spi_xfer_rec s_spi_hist[SPI_HIST_LEN];

enum led_pattern_mode {
    LED_MODE_OFF = 0,
    LED_MODE_SOLID,
    LED_MODE_RAINBOW,
    LED_MODE_PULSE
};

static enum led_pattern_mode s_led_mode = LED_MODE_RAINBOW;
static uint8_t s_led_r = 0, s_led_g = 0, s_led_b = 0;

static void app_set_led_color(uint8_t r, uint8_t g, uint8_t b)
{
    s_led_r = r;
    s_led_g = g;
    s_led_b = b;
#if DT_NODE_HAS_STATUS(STRIP_NODE, okay)
    if (device_is_ready(strip)) {
        pixels[0].r = r;
        pixels[0].g = g;
        pixels[0].b = b;
        uint32_t t0 = k_cycle_get_32();
        int ret = led_strip_update_rgb(strip, pixels, STRIP_NUM_PIXELS);
        uint32_t dur_us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);

        k_spinlock_key_t key = k_spin_lock(&s_spi_mon_lock);
        s_spi_mon.xfer_count++;
        if (ret) {
            s_spi_mon.err_count++;
        }
        s_spi_mon.last_ret = ret;
        s_spi_mon.last_ms = k_uptime_get_32();
        s_spi_mon.last_dur_us = dur_us;
        s_spi_mon.grb[0] = g;
        s_spi_mon.grb[1] = r;
        s_spi_mon.grb[2] = b;

        struct spi_xfer_rec *rec = &s_spi_hist[(s_spi_mon.xfer_count - 1) % SPI_HIST_LEN];
        rec->seq = s_spi_mon.xfer_count;
        rec->t_ms = s_spi_mon.last_ms;
        rec->dur_us = (uint16_t)MIN(dur_us, UINT16_MAX);
        rec->ret = (int16_t)ret;
        memcpy(rec->grb, s_spi_mon.grb, sizeof(rec->grb));
        k_spin_unlock(&s_spi_mon_lock, key);
    }
#endif
}

static void hsv_to_rgb(uint16_t h, uint8_t s, uint8_t v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint8_t region, remainder, p, q, t;
    if (s == 0) {
        *r = v; *g = v; *b = v;
        return;
    }
    region = h / 43;
    remainder = (h - (region * 43)) * 6;
    p = (v * (255 - s)) >> 8;
    q = (v * (255 - ((s * remainder) >> 8))) >> 8;
    t = (v * (255 - ((s * (255 - remainder)) >> 8))) >> 8;

    switch (region) {
        case 0: *r = v; *g = t; *b = p; break;
        case 1: *r = q; *g = v; *b = p; break;
        case 2: *r = p; *g = v; *b = t; break;
        case 3: *r = p; *g = q; *b = v; break;
        case 4: *r = t; *g = p; *b = v; break;
        default: *r = v; *g = p; *b = q; break;
    }
}

/* ── 2. Bluetooth BLE & Nordic UART Service (NUS) ─────────────────── */
static char s_assigned_ip[32] = "Not Connected";
static bool s_has_ip = false;
static struct bt_conn *current_conn;

static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA(BT_DATA_NAME_COMPLETE, "ESP32-S3-Zephyr", 15),
};

static const struct bt_data sd[] = {
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_NUS_SRV_VAL),
};

static void nus_notif_enabled(bool enabled, void *ctx)
{
    ARG_UNUSED(ctx);
    LOG_INF("[BLE NUS] Notification state changed: %s", enabled ? "ENABLED" : "DISABLED");
}

static void nus_send_response(struct bt_conn *conn, const char *str)
{
    if (!conn) return;
    size_t len = strlen(str);
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = MIN(len - offset, 20);
        bt_nus_send(conn, str + offset, chunk);
        offset += chunk;
        k_msleep(10);
    }
}

static void nus_received(struct bt_conn *conn, const void *data, uint16_t len, void *ctx)
{
    ARG_UNUSED(ctx);
    char rx_buf[128];
    uint16_t copy_len = MIN(len, sizeof(rx_buf) - 1);
    memcpy(rx_buf, data, copy_len);
    rx_buf[copy_len] = '\0';

    while (copy_len > 0 && (rx_buf[copy_len - 1] == '\r' || rx_buf[copy_len - 1] == '\n' || rx_buf[copy_len - 1] == ' ')) {
        rx_buf[--copy_len] = '\0';
    }

    LOG_INF("[BLE NUS RX] '%s'", rx_buf);

    if (strcmp(rx_buf, "help") == 0) {
        nus_send_response(conn,
            "\r\n================ BLE NUS CLI ================\r\n"
            " sysinfo            : Show board status\r\n"
            " mmap info          : Read 128KB Flash MMAP\r\n"
            " mmap memo <text>   : Save memo to Flash\r\n"
            " led <r> <g> <b>    : Set WS2812 RGB (0-255)\r\n"
            " rgb <rainbow|pulse|off> : Animation mode\r\n"
            " reboot             : Cold reset ESP32-S3\r\n"
            "=============================================\r\n");
    } else if (strcmp(rx_buf, "sysinfo") == 0 || strcmp(rx_buf, "app sysinfo") == 0) {
        char buf[256];
        snprintf(buf, sizeof(buf),
            "\r\n[Zephyr-S3 System Info]\r\n"
            " Kernel : %s\r\n"
            " Uptime : %u sec\r\n"
            " Wi-Fi  : %s\r\n"
            " LED    : Mode %d\r\n"
            " MMAP   : Phys 0x%08X (128KB)\r\n",
            KERNEL_VERSION_STRING,
            (uint32_t)(k_uptime_get() / 1000),
            s_assigned_ip,
            s_led_mode,
            mmap_storage_get_phys_addr());
        nus_send_response(conn, buf);
    } else if (strcmp(rx_buf, "mmap info") == 0 || strcmp(rx_buf, "mmap") == 0) {
        const mmap_nv_header_t *hdr = mmap_storage_get_header();
        char buf[256];
        if (hdr) {
            snprintf(buf, sizeof(buf),
                "\r\n[128KB Flash MMAP Storage]\r\n"
                " Boot Count  : %u\r\n"
                " Write Count : %u\r\n"
                " Device Tag  : %s\r\n"
                " User Memo   : %s\r\n",
                hdr->boot_count, hdr->write_count, hdr->device_tag, hdr->user_memo);
        } else {
            snprintf(buf, sizeof(buf), "\r\n[MMAP Error] Storage not initialized\r\n");
        }
        nus_send_response(conn, buf);
    } else if (strncmp(rx_buf, "mmap memo ", 10) == 0) {
        const char *memo = rx_buf + 10;
        if (mmap_storage_save_memo(memo)) {
            char buf[160];
            snprintf(buf, sizeof(buf), "\r\n[MMAP OK] Saved memo: '%s'\r\n", memo);
            nus_send_response(conn, buf);
        } else {
            nus_send_response(conn, "\r\n[MMAP ERR] Save failed!\r\n");
        }
    } else if (strncmp(rx_buf, "led ", 4) == 0) {
        char *endp;
        int r = (int)strtol(rx_buf + 4, &endp, 10);
        int g = (int)strtol(endp, &endp, 10);
        int b = (int)strtol(endp, NULL, 10);
        s_led_mode = LED_MODE_SOLID;
        app_set_led_color((uint8_t)r, (uint8_t)g, (uint8_t)b);
        char buf[64];
        snprintf(buf, sizeof(buf), "\r\n[LED OK] Color R:%d G:%d B:%d\r\n", r, g, b);
        nus_send_response(conn, buf);
    } else if (strncmp(rx_buf, "rgb ", 4) == 0) {
        const char *mode = rx_buf + 4;
        if (strcmp(mode, "rainbow") == 0) {
            s_led_mode = LED_MODE_RAINBOW;
            nus_send_response(conn, "\r\n[LED] Rainbow mode activated\r\n");
        } else if (strcmp(mode, "pulse") == 0) {
            s_led_mode = LED_MODE_PULSE;
            nus_send_response(conn, "\r\n[LED] Pulse mode activated\r\n");
        } else if (strcmp(mode, "off") == 0) {
            s_led_mode = LED_MODE_OFF;
            app_set_led_color(0, 0, 0);
            nus_send_response(conn, "\r\n[LED] Off\r\n");
        } else {
            nus_send_response(conn, "\r\nUsage: rgb <rainbow|pulse|off>\r\n");
        }
    } else if (strcmp(rx_buf, "reboot") == 0) {
        nus_send_response(conn, "\r\n[Rebooting ESP32-S3...]\r\n");
        k_msleep(500);
        sys_reboot(SYS_REBOOT_COLD);
    } else {
        char tx_buf[160];
        snprintf(tx_buf, sizeof(tx_buf), "\r\n[Echo] %s (Type 'help' for commands)\r\n", rx_buf);
        nus_send_response(conn, tx_buf);
    }
}

static struct bt_nus_cb nus_listener = {
    .notif_enabled = nus_notif_enabled,
    .received = nus_received,
};

static void connected(struct bt_conn *conn, uint8_t err)
{
    if (err) {
        LOG_ERR("BLE Connection failed (err %u)", err);
        bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
        return;
    }
    LOG_INF("BLE Client Connected!");
    current_conn = bt_conn_ref(conn);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    LOG_INF("BLE Client Disconnected (reason %u)", reason);
    if (current_conn) {
        bt_conn_unref(current_conn);
        current_conn = NULL;
    }
    int err = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
    if (err) {
        LOG_ERR("Failed to restart BLE advertising: %d", err);
    } else {
        LOG_INF("BLE Advertising restarted successfully.");
    }
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
};

static void init_bluetooth(void)
{
    int err = bt_nus_cb_register(&nus_listener, NULL);
    if (err) {
        LOG_ERR("Failed to register NUS callback: %d", err);
        return;
    }

    err = bt_enable(NULL);
    if (err) {
        LOG_ERR("Failed to enable Bluetooth: %d", err);
        return;
    }

    err = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
    if (err) {
        LOG_ERR("BLE advertising failed to start: %d", err);
        return;
    }

    LOG_INF("BLE 5.0 Nordic UART Service (NUS) active! Name: 'ESP32-S3-Zephyr'");
}

/* ── 3. Wi-Fi DHCP Event Management ──────────────────────────────── */
static struct net_mgmt_event_callback mgmt_cb;
static struct net_mgmt_event_callback wifi_conn_cb;

static void net_event_handler(struct net_mgmt_event_callback *cb,
                             uint32_t mgmt_event, struct net_if *iface)
{
    if (mgmt_event == NET_EVENT_IPV4_DHCP_BOUND) {
        char buf[NET_IPV4_ADDR_LEN];
        const struct in_addr *addr = &iface->config.dhcpv4.requested_ip;
        net_addr_ntop(AF_INET, addr, buf, sizeof(buf));
        snprintf(s_assigned_ip, sizeof(s_assigned_ip), "%s", buf);
        s_has_ip = true;

        LOG_INF("==================================================");
        LOG_INF("[Wi-Fi] DHCP Bound! Assigned IP: %s", s_assigned_ip);
        LOG_INF("[Web Server] Dashboard: http://%s", s_assigned_ip);
        LOG_INF("==================================================");
    }
}

static void wifi_conn_handler(struct net_mgmt_event_callback *cb,
                             uint32_t mgmt_event, struct net_if *iface)
{
    if (mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT) {
        const struct wifi_status *status = (const struct wifi_status *)cb->info;
        if (status && status->status == 0) {
            LOG_INF("[Wi-Fi] Connected to AP! Requesting DHCP IP...");
            net_dhcpv4_start(iface ? iface : net_if_get_default());
        } else {
            LOG_WRN("[Wi-Fi] Connect attempt failed (status %d)", status ? status->status : -1);
        }
    }
}

static void init_wifi_events(void)
{
    net_mgmt_init_event_callback(&mgmt_cb, net_event_handler,
                                 NET_EVENT_IPV4_DHCP_BOUND);
    net_mgmt_add_event_callback(&mgmt_cb);

    net_mgmt_init_event_callback(&wifi_conn_cb, wifi_conn_handler,
                                 NET_EVENT_WIFI_CONNECT_RESULT);
    net_mgmt_add_event_callback(&wifi_conn_cb);
}

/* ── 4. Embedded HTTP Web Server (Port 80) ────────────────────────── */
#define HTTP_SERVER_STACK_SIZE 4096
#define HTTP_SERVER_PRIORITY   8

static const char HTTP_DASHBOARD_HTML[] =
    "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32-S3 Zephyr RTOS Dashboard</title>"
    "<style>"
    "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:#0f172a;color:#f8fafc;margin:0;padding:16px;display:flex;justify-content:center;}"
    ".container{width:100%;max-width:680px;display:flex;flex-direction:column;gap:16px;}"
    ".card{background:#1e293b;border-radius:12px;padding:20px;box-shadow:0 8px 24px rgba(0,0,0,0.4);border:1px solid #334155;}"
    "h1{font-size:20px;color:#38bdf8;margin:0 0 12px 0;display:flex;align-items:center;gap:8px;}"
    "h2{font-size:15px;color:#cbd5e1;margin:0 0 12px 0;border-bottom:1px solid #334155;padding-bottom:6px;}"
    ".badge{background:#0284c7;color:#fff;font-size:11px;padding:3px 8px;border-radius:20px;}"
    ".info-grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:8px;}"
    ".info-box{background:#0f172a;padding:10px;border-radius:8px;border-left:3px solid #38bdf8;}"
    ".info-title{font-size:10px;color:#94a3b8;text-transform:uppercase;}"
    ".info-value{font-size:13px;font-weight:bold;margin-top:2px;color:#f1f5f9;word-break:break-all;}"
    ".btn-group{display:grid;grid-template-columns:repeat(auto-fit,minmax(90px,1fr));gap:8px;margin-top:10px;}"
    "button{background:#38bdf8;color:#0f172a;border:none;padding:10px;border-radius:6px;font-weight:bold;cursor:pointer;font-size:12px;transition:0.15s;}"
    "button:hover{background:#7dd3fc;}"
    ".btn-danger{background:#ef4444;color:#fff;}"
    ".btn-danger:hover{background:#f87171;}"
    ".btn-green{background:#10b981;color:#fff;}"
    ".btn-purple{background:#a855f7;color:#fff;}"
    ".btn-rainbow{background:linear-gradient(90deg,#f43f5e,#fbbf24,#10b981,#3b82f6);color:#fff;}"
    "input[type='text'],input[type='file']{background:#0f172a;border:1px solid #475569;color:#f8fafc;padding:8px 12px;border-radius:6px;font-size:12px;width:100%;box-sizing:border-box;}"
    "pre{background:#020617;padding:12px;border-radius:8px;font-family:monospace;font-size:11px;overflow-x:auto;max-height:220px;color:#38bdf8;border:1px solid #1e293b;}"
    ".bar-bg{background:#334155;border-radius:6px;height:12px;width:100%;overflow:hidden;margin-top:8px;}"
    ".bar-fill{background:#a855f7;height:100%;width:0%;transition:width 0.2s;}"
    "</style></head><body><div class='container'>"

    "<!-- 1. System Info -->"
    "<div class='card'>"
    "<h1>ESP32-S3 Zephyr RTOS <span class='badge'>v3.7.0 LTS</span></h1>"
    "<div class='info-grid'>"
    "<div class='info-box'><div class='info-title'>Architecture</div><div class='info-value'>Xtensa Dual-Core @ 240MHz</div></div>"
    "<div class='info-box'><div class='info-title'>Flash / PSRAM</div><div class='info-value'>16MB Flash / 8MB Octal</div></div>"
    "<div class='info-box'><div class='info-title'>Bluetooth BLE 5.0</div><div class='info-value'>NUS Active (ESP32-S3-Zephyr)</div></div>"
    "<div class='info-box'><div class='info-title'>Bootloader</div><div class='info-value'>MCUboot Dual-Slot A/B</div></div>"
    "</div>"
    "<h2>WS2812 RGB LED (GPIO 48 via SPI3)</h2>"
    "<div class='btn-group'>"
    "<button onclick='setLed(255,0,0)'>🔴 Red</button>"
    "<button onclick='setLed(0,255,0)'>🟢 Green</button>"
    "<button onclick='setLed(0,0,255)'>🔵 Blue</button>"
    "<button onclick='setMode(\"rainbow\")' class='btn-rainbow'>🌈 Rainbow</button>"
    "<button onclick='setLed(0,0,0)'>⚫ Off</button>"
    "<button onclick='reboot()' class='btn-danger'>⚡ Reboot</button>"
    "</div></div>"

    "<!-- SPI3 Waveform -->"
    "<div class='card'>"
    "<h2>📈 SPI3 통신 파형 (WS2812 LED, MOSI=GPIO48)</h2>"
    "<div class='info-grid'>"
    "<div class='info-box'><div class='info-title'>Clock / Mode</div><div class='info-value' id='spi-clk'>--</div></div>"
    "<div class='info-box'><div class='info-title'>Transfers / Errors</div><div class='info-value' id='spi-cnt'>--</div></div>"
    "<div class='info-box'><div class='info-title'>Last Transfer</div><div class='info-value' id='spi-last'>--</div></div>"
    "<div class='info-box'><div class='info-title'>Data (GRB)</div><div class='info-value' id='spi-data'>--</div></div>"
    "</div>"
    "<div style='display:flex;justify-content:space-between;align-items:center;font-size:11px;color:#94a3b8;margin:10px 0 4px;'>"
    "<span>실시간 전송 타임라인 (200ms 스트리밍)</span>"
    "<select id='spi-win' style='background:#0f172a;color:#f8fafc;border:1px solid #475569;border-radius:4px;padding:2px 6px;'>"
    "<option value='2000'>2초</option><option value='5000' selected>5초</option><option value='10000'>10초</option></select>"
    "</div>"
    "<canvas id='spi-live' width='640' height='190' style='width:100%;border-radius:8px;border:1px solid #1e293b;'></canvas>"
    "<div style='font-size:11px;color:#94a3b8;margin:10px 0 0;'>최근 전송 비트 파형</div>"
    "<div class='btn-group' style='margin:8px 0;'>"
    "<button onclick='spiSetZoom(0)'>전체 24bit</button>"
    "<button onclick='spiSetZoom(1)'>G byte</button>"
    "<button onclick='spiSetZoom(2)'>R byte</button>"
    "<button onclick='spiSetZoom(3)'>B byte</button>"
    "</div>"
    "<canvas id='spi-canvas' width='640' height='170' style='width:100%;border-radius:8px;border:1px solid #1e293b;'></canvas>"
    "<div style='font-size:11px;color:#94a3b8;margin-top:6px;'>"
    "<label><input type='checkbox' id='spi-auto' checked> 실시간 갱신 (0.2초)</label> · "
    "송신 데이터로 재구성한 논리 파형입니다(핀 측정값 아님). SCLK는 내부 클럭이며 핀으로 출력되지 않습니다."
    "</div></div>"

    "<!-- 2. 128KB Flash MMAP Storage -->"
    "<div class='card'>"
    "<h2>💾 128KB Flash MMAP 비휘발성 저장소 (Hardware MMU)</h2>"
    "<div class='info-grid'>"
    "<div class='info-box'><div class='info-title'>Physical Flash Address</div><div class='info-value'>0x00F10000 (128 KB)</div></div>"
    "<div class='info-box'><div class='info-title'>Virtual Memory Address</div><div class='info-value' id='mmap-virt'>0x3C... (0-Copy)</div></div>"
    "<div class='info-box'><div class='info-title'>Boot Count / Writes</div><div class='info-value' id='mmap-counts'>-- / --</div></div>"
    "<div class='info-box'><div class='info-title'>Device Tag</div><div class='info-value' id='mmap-tag'>--</div></div>"
    "</div>"
    "<div style='margin-top:10px;'>"
    "<div style='font-size:12px; color:#94a3b8; margin-bottom:4px;'>영구 저장 사용자 메모 (Flash User Memo):</div>"
    "<div style='display:flex; gap:8px;'>"
    "<input type='text' id='mmap-memo-input' placeholder='플래시에 영구 보존할 메모 입력...'>"
    "<button class='btn-green' onclick='saveMemo()' style='flex:0 0 80px;'>저장</button>"
    "</div></div>"
    "<div style='margin-top:14px;'>"
    "<div style='display:flex; justify-content:space-between; align-items:center; margin-bottom:6px;'>"
    "<span style='font-size:12px; color:#94a3b8;'>실시간 128KB Flash Hex Dump 뷰어:</span>"
    "<button onclick='fetchDump()' style='padding:4px 10px; font-size:11px;'>🔄 새로고침</button>"
    "</div>"
    "<pre id='hex-dump-pre'>Hex dump loading...</pre>"
    "</div></div>"

    "<!-- 3. Dual OTA / File Upload -->"
    "<div class='card'>"
    "<h2>🚀 Dual OTA 무선 펌웨어 & 파일 업로드</h2>"
    "<div style='font-size:12px; color:#94a3b8; margin-bottom:8px;'>"
    "실행 슬롯: <span class='badge' style='background:#10b981;'>Slot 0 (0x00010000)</span> | "
    "타겟 슬롯: <span class='badge' style='background:#a855f7;'>Slot 1 (0x00110000)</span>"
    "</div>"
    "<div style='display:flex; gap:8px; margin-top:8px;'>"
    "<input type='file' id='ota-file-input' accept='.bin'>"
    "<button class='btn-purple' onclick='uploadFirmware()' style='flex:0 0 100px;'>OTA 업로드</button>"
    "</div>"
    "<div id='ota-progress-box' style='display:none; margin-top:10px;'>"
    "<div class='bar-bg'><div id='ota-bar' class='bar-fill'></div></div>"
    "<div id='ota-status' style='font-size:11px; color:#c084fc; margin-top:4px; text-align:center;'>0% 업로드 중...</div>"
    "</div></div>"

    "</div><script>"
    "function setLed(r,g,b){fetch('/api/led?r='+r+'&g='+g+'&b='+b);}"
    "function setMode(m){fetch('/api/rgb?mode='+m);}"
    "function reboot(){if(confirm('Reboot ESP32-S3?')){fetch('/api/reboot');}}"
    "function fetchMmapInfo(){"
    "  fetch('/api/mmap/info').then(r=>r.json()).then(d=>{"
    "    document.getElementById('mmap-virt').innerText = d.virt_addr;"
    "    document.getElementById('mmap-counts').innerText = d.boot_count + ' 회 / ' + d.write_count + ' 회';"
    "    document.getElementById('mmap-tag').innerText = d.device_tag;"
    "    document.getElementById('mmap-memo-input').value = d.user_memo;"
    "  });"
    "}"
    "function saveMemo(){"
    "  const txt = document.getElementById('mmap-memo-input').value;"
    "  fetch('/api/mmap/memo?text='+encodeURIComponent(txt)).then(()=>{fetchMmapInfo();fetchDump();});"
    "}"
    "function fetchDump(){"
    "  fetch('/api/mmap/dump').then(r=>r.text()).then(t=>{"
    "    document.getElementById('hex-dump-pre').innerText = t;"
    "  });"
    "}"
    "function uploadFirmware(){"
    "  const inp = document.getElementById('ota-file-input');"
    "  if(!inp.files || !inp.files[0]){alert('업로드할 firmware.bin 파일을 선택하세요.');return;}"
    "  const f = inp.files[0];"
    "  const box = document.getElementById('ota-progress-box');"
    "  const bar = document.getElementById('ota-bar');"
    "  const st = document.getElementById('ota-status');"
    "  box.style.display='block';"
    "  const xhr = new XMLHttpRequest();"
    "  xhr.open('POST', '/api/ota/upload', true);"
    "  xhr.upload.onprogress = e => {"
    "    if(e.lengthComputable){"
    "      const pct = Math.round((e.loaded/e.total)*100);"
    "      bar.style.width=pct+'%';"
    "      st.innerText=pct+'% 전송 중 ('+Math.round(e.loaded/1024)+' KB / '+Math.round(e.total/1024)+' KB)...';"
    "    }"
    "  };"
    "  xhr.onload = () => {"
    "    if(xhr.status===200){"
    "      bar.style.width='100%';"
    "      st.innerText='✅ 펌웨어 업로드 완료! MCUboot 업그레이드 요청 후 2초 뒤 자동 재부팅됩니다.';"
    "    } else {"
    "      st.innerText='❌ 업로드 실패: '+xhr.responseText;"
    "    }"
    "  };"
    "  xhr.onerror = () => { st.innerText='❌ 네트워크 에러!'; };"
    "  xhr.send(f);"
    "}"
    "var spiZoom=0,spiSeq=0,spiRecs=[],spiLast=null,spiNow=0,spiSync=0,spiBusy=false;"
    "function spiSetZoom(z){spiZoom=z;if(spiLast)drawSpi(spiLast);}"
    "function fetchSpi(){if(spiBusy)return;spiBusy=true;"
    "fetch('/api/spi/stream?since='+spiSeq).then(r=>r.json()).then(d=>{"
    "  spiBusy=false;"
    "  if(d.xfer_count<spiSeq)spiRecs=[];"
    "  spiSeq=d.recs.length?d.recs[d.recs.length-1][0]:d.xfer_count;spiNow=d.now_ms;spiSync=performance.now();"
    "  d.recs.forEach(function(a){spiRecs.push({t:a[1],dur:a[2],ret:a[3],grb:[a[4],a[5],a[6]]});});"
    "  while(spiRecs.length&&spiRecs[0].t<d.now_ms-11000)spiRecs.shift();"
    "  var h=function(v){return ('0'+v.toString(16).toUpperCase()).slice(-2);};"
    "  document.getElementById('spi-clk').innerText=(d.freq_hz/1e6)+' MHz / Mode 1';"
    "  var rate=spiRecs.filter(function(r){return r.t>d.now_ms-1000;}).length;"
    "  document.getElementById('spi-cnt').innerText=d.xfer_count+' / '+d.err_count+' (' +rate+'/s)';"
    "  document.getElementById('spi-last').innerText=d.xfer_count?((d.now_ms-d.last_ms)+' ms 전, '+d.dur_us+' us'):'전송 없음';"
    "  document.getElementById('spi-data').innerText='G '+h(d.grb[0])+'  R '+h(d.grb[1])+'  B '+h(d.grb[2]);"
    "  spiLast=d;drawSpi(d);"
    "}).catch(function(){spiBusy=false;});}"
    "function drawLive(){"
    "  requestAnimationFrame(drawLive);"
    "  if(!spiSync||!document.getElementById('spi-auto').checked)return;"
    "  var c=document.getElementById('spi-live'),x=c.getContext('2d'),W=c.width,H=c.height,L=56,R=W-8;"
    "  var win=+document.getElementById('spi-win').value,now=spiNow+Math.min(performance.now()-spiSync,1000);"
    "  function px(t){return L+(R-L)*(1-(now-t)/win);}"
    "  x.fillStyle='#020617';x.fillRect(0,0,W,H);"
    "  var step=win<=2000?250:(win<=5000?500:1000);"
    "  x.strokeStyle='#1e293b';x.lineWidth=1;x.font='10px monospace';x.fillStyle='#64748b';x.textAlign='center';"
    "  for(var g=Math.ceil((now-win)/step)*step;g<=now;g+=step){var gx=px(g);"
    "    x.beginPath();x.moveTo(gx,6);x.lineTo(gx,H-14);x.stroke();x.fillText('-'+((now-g)/1000).toFixed(2)+'s',gx,H-3);}"
    "  x.textAlign='left';x.font='11px monospace';"
    "  x.fillStyle='#38bdf8';x.fillText('MOSI',6,30);x.fillStyle='#94a3b8';x.fillText('LED',6,60);"
    "  x.fillStyle='#ef4444';x.fillText('R',6,100);x.fillStyle='#22c55e';x.fillText('G',18,100);x.fillStyle='#3b82f6';x.fillText('B',30,100);"
    "  var vis=spiRecs.filter(function(r){return r.t>=now-win-200;});"
    "  for(var i=0;i<vis.length;i++){var a=Math.max(px(vis[i].t),L),b=i+1<vis.length?px(vis[i+1].t):px(now);"
    "    if(b<=L)continue;var q=vis[i].grb;x.fillStyle='rgb('+q[1]+','+q[0]+','+q[2]+')';x.fillRect(a,50,Math.min(b,R)-a,14);}"
    "  x.strokeStyle='#38bdf8';x.lineWidth=1.5;x.beginPath();x.moveTo(L,36);"
    "  vis.forEach(function(r){var a=px(r.t);if(a<L)return;x.lineTo(a,36);x.lineTo(a,18);x.lineTo(a+2,18);x.lineTo(a+2,36);});"
    "  x.lineTo(R,36);x.stroke();"
    "  vis.forEach(function(r){if(r.ret){var a=px(r.t);x.fillStyle='#ef4444';x.fillRect(a-1,14,4,4);}});"
    "  var top=74,bot=H-20;"
    "  [[1,'#ef4444'],[0,'#22c55e'],[2,'#3b82f6']].forEach(function(ch){"
    "    x.strokeStyle=ch[1];x.lineWidth=1.5;x.beginPath();var started=false,py=0;"
    "    vis.forEach(function(r){var a=Math.max(px(r.t),L),yy=bot-(bot-top)*r.grb[ch[0]]/255;"
    "      if(!started){x.moveTo(a,yy);started=true;}else{x.lineTo(a,py);x.lineTo(a,yy);}py=yy;});"
    "    if(started){x.lineTo(R,py);x.stroke();}});"
    "}"
    "function drawSpi(d){"
    "  var c=document.getElementById('spi-canvas'),x=c.getContext('2d'),W=c.width,H=c.height,L=56;"
    "  x.fillStyle='#020617';x.fillRect(0,0,W,H);"
    "  var names=['G','R','B'],b0=spiZoom?(spiZoom-1)*8:0,nb=spiZoom?8:24,tail=spiZoom?0:16;"
    "  function wsBit(i){return (d.grb[i>>3]>>(7-(i&7)))&1;}"
    "  var lv=[];"
    "  for(var k=0;k<nb;k++){var f=wsBit(b0+k)?d.one_frame:d.zero_frame;for(var s=7;s>=0;s--)lv.push((f>>s)&1);}"
    "  var nd=lv.length;for(var t=0;t<tail;t++)lv.push(0);"
    "  var N=lv.length,pw=(W-L-8)/N;"
    "  var ck=[],mo=[];for(var n=0;n<N;n++){ck.push(n<nd?1:0,0);mo.push(lv[n],lv[n]);}"
    "  function trace(y0,col,a){x.strokeStyle=col;x.lineWidth=1.5;x.beginPath();var st=pw/2;"
    "    for(var n=0;n<a.length;n++){var yy=a[n]?y0:y0+26,xx=L+n*st;if(n==0)x.moveTo(xx,yy);else x.lineTo(xx,yy);x.lineTo(xx+st,yy);}"
    "    x.stroke();}"
    "  x.font='11px monospace';x.textAlign='left';x.fillStyle='#fbbf24';x.fillText('SCLK*',6,52);"
    "  x.fillStyle='#38bdf8';x.fillText('MOSI',6,98);x.fillText('IO48',6,110);"
    "  trace(34,'#fbbf24',ck);trace(84,'#38bdf8',mo);"
    "  x.setLineDash([2,3]);x.strokeStyle='#334155';x.lineWidth=1;"
    "  for(var k=0;k<=nb;k++){var xx=L+k*8*pw;x.beginPath();x.moveTo(xx,26);x.lineTo(xx,124);x.stroke();}"
    "  x.setLineDash([]);x.textAlign='center';"
    "  for(var k=0;k<nb;k++){var i=b0+k,bit=wsBit(i),cx=L+(k*8+4)*pw;"
    "    x.fillStyle=bit?'#10b981':'#64748b';x.fillText(bit,cx,138);"
    "    if(spiZoom||k%8==0){x.fillStyle='#cbd5e1';x.fillText(names[i>>3]+(7-(i&7)),cx,152);}}"
    "  if(tail){x.fillStyle='#64748b';x.fillText('RESET',L+(nd+tail/2)*pw,138);}"
    "  var us=1e6/d.freq_hz,t0=b0*8*us;x.fillStyle='#94a3b8';"
    "  x.textAlign='left';x.fillText(t0.toFixed(2)+' us',L,H-4);"
    "  x.textAlign='right';x.fillText((t0+N*us).toFixed(2)+' us',W-8,H-4);"
    "}"
    "setInterval(function(){if(document.getElementById('spi-auto').checked)fetchSpi();},200);"
    "requestAnimationFrame(drawLive);"
    "fetchMmapInfo(); fetchDump(); fetchSpi();"
    "</script></body></html>";

/* Shared by HTTP handlers (single server thread) */
static char s_http_buf[2048];

static void http_send_all(int fd, const char *p, size_t len)
{
    while (len > 0) {
        int sent = zsock_send(fd, p, MIN(len, 1024), 0);
        if (sent > 0) {
            p += sent;
            len -= sent;
        } else if (errno == EAGAIN || errno == ENOBUFS) {
            k_msleep(10);
        } else {
            break;
        }
    }
}

static void http_server_thread_entry(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    int serv_fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (serv_fd < 0) {
        LOG_ERR("Failed to create HTTP socket (%d)", errno);
        return;
    }

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(80);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (zsock_bind(serv_fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        LOG_ERR("HTTP bind failed (%d)", errno);
        zsock_close(serv_fd);
        return;
    }

    if (zsock_listen(serv_fd, 5) < 0) {
        LOG_ERR("HTTP listen failed (%d)", errno);
        zsock_close(serv_fd);
        return;
    }

    LOG_INF("HTTP Web Server listening on port 80");

    char rx_buffer[1024];
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = zsock_accept(serv_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            k_sleep(K_MSEC(100));
            continue;
        }

        int received = zsock_recv(client_fd, rx_buffer, sizeof(rx_buffer) - 1, 0);
        if (received > 0) {
            rx_buffer[received] = '\0';

            /* API: LED color */
            if (strstr(rx_buffer, "GET /api/led") != NULL) {
                char *r_str = strstr(rx_buffer, "r=");
                char *g_str = strstr(rx_buffer, "g=");
                char *b_str = strstr(rx_buffer, "b=");
                if (r_str && g_str && b_str) {
                    uint8_t r = atoi(r_str + 2);
                    uint8_t g = atoi(g_str + 2);
                    uint8_t b = atoi(b_str + 2);
                    s_led_mode = LED_MODE_SOLID;
                    app_set_led_color(r, g, b);
                }
                const char resp[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"status\":\"ok\"}";
                zsock_send(client_fd, resp, sizeof(resp) - 1, 0);
            }
            /* API: RGB mode */
            else if (strstr(rx_buffer, "GET /api/rgb?mode=rainbow") != NULL) {
                s_led_mode = LED_MODE_RAINBOW;
                const char resp[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"mode\":\"rainbow\"}";
                zsock_send(client_fd, resp, sizeof(resp) - 1, 0);
            }
            /* API: SPI3 transfer history stream (records newer than ?since=<seq>) */
            else if (strstr(rx_buffer, "GET /api/spi/stream") != NULL) {
                char *q = strstr(rx_buffer, "since=");
                uint32_t since = q ? (uint32_t)strtoul(q + 6, NULL, 10) : 0;
                struct spi_monitor mon;
                k_spinlock_key_t key = k_spin_lock(&s_spi_mon_lock);
                mon = s_spi_mon;
                k_spin_unlock(&s_spi_mon_lock, key);

                if (since > mon.xfer_count) {
                    since = 0;
                }
                uint32_t first = since + 1;
                if (mon.xfer_count - since > SPI_STREAM_MAX) {
                    first = mon.xfer_count - SPI_STREAM_MAX + 1;
                }

                size_t cap = sizeof(s_http_buf);
                int n = snprintf(s_http_buf, cap,
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
                    "{\"freq_hz\":%u,\"one_frame\":%u,\"zero_frame\":%u,\"led_mode\":%d,"
                    "\"xfer_count\":%u,\"err_count\":%u,\"last_ret\":%d,\"last_ms\":%u,\"now_ms\":%u,"
                    "\"dur_us\":%u,\"grb\":[%u,%u,%u],\"recs\":[",
                    (unsigned int)SPI_MON_FREQ_HZ, (unsigned int)SPI_MON_ONE_FRAME,
                    (unsigned int)SPI_MON_ZERO_FRAME, (int)s_led_mode,
                    mon.xfer_count, mon.err_count, mon.last_ret, mon.last_ms,
                    k_uptime_get_32(), mon.last_dur_us, mon.grb[0], mon.grb[1], mon.grb[2]);
                bool first_rec = true;
                for (uint32_t seq = first; seq <= mon.xfer_count && n < (int)cap - 80; seq++) {
                    struct spi_xfer_rec rec;
                    key = k_spin_lock(&s_spi_mon_lock);
                    rec = s_spi_hist[(seq - 1) % SPI_HIST_LEN];
                    k_spin_unlock(&s_spi_mon_lock, key);
                    if (rec.seq != seq) {
                        continue;
                    }
                    n += snprintf(s_http_buf + n, cap - n, "%s[%u,%u,%u,%d,%u,%u,%u]",
                                  first_rec ? "" : ",", rec.seq, rec.t_ms, rec.dur_us, rec.ret,
                                  rec.grb[0], rec.grb[1], rec.grb[2]);
                    first_rec = false;
                }
                n += snprintf(s_http_buf + n, cap - n, "]}");
                http_send_all(client_fd, s_http_buf, n);
            }
            /* API: SPI3 monitor (waveform viewer) */
            else if (strstr(rx_buffer, "GET /api/spi/status") != NULL) {
                struct spi_monitor mon;
                k_spinlock_key_t key = k_spin_lock(&s_spi_mon_lock);
                mon = s_spi_mon;
                k_spin_unlock(&s_spi_mon_lock, key);

                char json[448];
                snprintf(json, sizeof(json),
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\n\r\n"
                    "{\"bus\":\"SPI3\",\"mosi_gpio\":48,\"freq_hz\":%u,\"one_frame\":%u,\"zero_frame\":%u,"
                    "\"led_mode\":%d,\"xfer_count\":%u,\"err_count\":%u,\"last_ret\":%d,"
                    "\"last_ms\":%u,\"now_ms\":%u,\"dur_us\":%u,\"grb\":[%u,%u,%u]}",
                    (unsigned int)SPI_MON_FREQ_HZ, (unsigned int)SPI_MON_ONE_FRAME,
                    (unsigned int)SPI_MON_ZERO_FRAME, (int)s_led_mode,
                    mon.xfer_count, mon.err_count, mon.last_ret,
                    mon.last_ms, k_uptime_get_32(), mon.last_dur_us,
                    mon.grb[0], mon.grb[1], mon.grb[2]);
                zsock_send(client_fd, json, strlen(json), 0);
            }
            /* API: MMAP Info */
            else if (strstr(rx_buffer, "GET /api/mmap/info") != NULL) {
                const mmap_nv_header_t *hdr = mmap_storage_get_header();
                char json[512];
                if (hdr) {
                    snprintf(json, sizeof(json),
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
                        "{\"magic\":\"0x%08X\",\"boot_count\":%u,\"write_count\":%u,"
                        "\"device_tag\":\"%s\",\"user_memo\":\"%s\","
                        "\"virt_addr\":\"0x%08X\",\"phys_addr\":\"0x%08X\"}",
                        hdr->magic, hdr->boot_count, hdr->write_count,
                        hdr->device_tag, hdr->user_memo,
                        mmap_storage_get_virt_addr(), mmap_storage_get_phys_addr());
                } else {
                    snprintf(json, sizeof(json), "HTTP/1.1 500 Error\r\n\r\n{\"error\":\"mmap_error\"}");
                }
                zsock_send(client_fd, json, strlen(json), 0);
            }
            /* API: MMAP Save Memo */
            else if (strstr(rx_buffer, "GET /api/mmap/memo") != NULL) {
                char *t_str = strstr(rx_buffer, "text=");
                if (t_str) {
                    char memo_buf[256];
                    char *end = strchr(t_str + 5, ' ');
                    size_t mlen = end ? (size_t)(end - (t_str + 5)) : strlen(t_str + 5);
                    mlen = MIN(mlen, sizeof(memo_buf) - 1);
                    memcpy(memo_buf, t_str + 5, mlen);
                    memo_buf[mlen] = '\0';
                    mmap_storage_save_memo(memo_buf);
                }
                const char resp[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"status\":\"saved\"}";
                zsock_send(client_fd, resp, sizeof(resp) - 1, 0);
            }
            /* API: MMAP Hex Dump */
            else if (strstr(rx_buffer, "GET /api/mmap/dump") != NULL) {
                char *dump_buf = s_http_buf;
                mmap_storage_hex_dump(0, 512, dump_buf, sizeof(s_http_buf));
                char hdr[128];
                int hlen = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n",
                    (int)strlen(dump_buf));
                zsock_send(client_fd, hdr, hlen, 0);
                zsock_send(client_fd, dump_buf, strlen(dump_buf), 0);
            }
            /* API: OTA Firmware / File Upload to Flash */
            else if (strstr(rx_buffer, "POST /api/ota/upload") != NULL ||
                     strstr(rx_buffer, "POST /api/fs/upload") != NULL) {
                char *cl_str = strstr(rx_buffer, "Content-Length: ");
                int content_len = cl_str ? atoi(cl_str + 16) : 0;

                LOG_INF("[OTA] Receiving firmware upload (%d bytes)", content_len);

                /* Erase Secondary Flash Slot (Slot 1 @ 0x00110000, 1MB max) */
                uint32_t target_addr = 0x00110000;
                uint32_t erase_len = ((content_len + 4095) / 4096) * 4096;
                if (erase_len < 65536) erase_len = 65536;
                esp_flash_erase_region(NULL, target_addr, erase_len);

                char *body = strstr(rx_buffer, "\r\n\r\n");
                int total_written = 0;
                if (body) {
                    body += 4;
                    int header_len = (int)(body - rx_buffer);
                    int body_in_buf = received - header_len;
                    if (body_in_buf > 0) {
                        esp_flash_write(NULL, body, target_addr + total_written, body_in_buf);
                        total_written += body_in_buf;
                    }
                }

                while (total_written < content_len) {
                    int r = zsock_recv(client_fd, rx_buffer, sizeof(rx_buffer), 0);
                    if (r <= 0) break;
                    esp_flash_write(NULL, rx_buffer, target_addr + total_written, r);
                    total_written += r;
                }

                LOG_INF("[OTA] Wrote %d bytes to Secondary Slot (0x%08X)", total_written, target_addr);

                const char ok_resp[] = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nOTA_SUCCESS";
                zsock_send(client_fd, ok_resp, sizeof(ok_resp) - 1, 0);
                zsock_close(client_fd);

                k_sleep(K_MSEC(1500));
                sys_reboot(SYS_REBOOT_COLD);
                continue;
            }
            /* API: Reboot */
            else if (strstr(rx_buffer, "GET /api/reboot") != NULL) {
                const char resp[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"status\":\"rebooting\"}";
                zsock_send(client_fd, resp, sizeof(resp) - 1, 0);
                zsock_close(client_fd);
                k_sleep(K_MSEC(500));
                sys_reboot(SYS_REBOOT_COLD);
                continue;
            }
            /* Serve Dashboard HTML */
            else {
                char header[128];
                int hlen = snprintf(header, sizeof(header),
                    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
                    (int)(sizeof(HTTP_DASHBOARD_HTML) - 1));
                zsock_send(client_fd, header, hlen, 0);

                size_t to_send = sizeof(HTTP_DASHBOARD_HTML) - 1;
                const char *p = HTTP_DASHBOARD_HTML;
                char chunk_buf[512];
                while (to_send > 0) {
                    size_t chunk = to_send > sizeof(chunk_buf) ? sizeof(chunk_buf) : to_send;
                    memcpy(chunk_buf, p, chunk);
                    int sent = zsock_send(client_fd, chunk_buf, chunk, 0);
                    if (sent > 0) {
                        p += sent;
                        to_send -= sent;
                        k_msleep(5);
                    } else if (errno == EAGAIN || errno == ENOBUFS) {
                        k_msleep(20);
                    } else {
                        LOG_WRN("zsock_send failed: %d (errno %d)", sent, errno);
                        break;
                    }
                }
            }
        }
        zsock_close(client_fd);
    }
}

K_THREAD_DEFINE(http_server_tid, HTTP_SERVER_STACK_SIZE,
                http_server_thread_entry, NULL, NULL, NULL,
                HTTP_SERVER_PRIORITY, 0, 0);

/* ── 5. Heartbeat & LED Animation Thread (10Hz) ───────────────────── */
#define HEARTBEAT_STACK_SIZE 2048
#define HEARTBEAT_PRIORITY   7

static void heartbeat_thread_entry(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    LOG_INF("Heartbeat & LED animation thread started (Priority: %d)", HEARTBEAT_PRIORITY);

    uint16_t hue = 0;
    uint32_t ticks = 0;
    uint8_t pulse_val = 0;
    int8_t pulse_dir = 5;

    while (1) {
        k_sleep(K_MSEC(50));
        ticks++;

        if (s_led_mode == LED_MODE_RAINBOW) {
            uint8_t r, g, b;
            hsv_to_rgb(hue, 255, 120, &r, &g, &b);
            app_set_led_color(r, g, b);
            hue = (hue + 2) % 256;
        } else if (s_led_mode == LED_MODE_PULSE) {
            pulse_val += pulse_dir;
            if (pulse_val >= 200 || pulse_val <= 10) {
                pulse_dir = -pulse_dir;
            }
            app_set_led_color(0, 0, pulse_val);
        } else if (s_led_mode == LED_MODE_OFF) {
            app_set_led_color(0, 0, 0);
        }

        if (ticks % 20 == 0) {
            uint32_t uptime_sec = (uint32_t)(k_uptime_get() / 1000);
            LOG_DBG("Heartbeat tick (Uptime: %u sec, IP: %s)", uptime_sec, s_assigned_ip);
        }
    }
}

K_THREAD_DEFINE(heartbeat_tid, HEARTBEAT_STACK_SIZE,
                heartbeat_thread_entry, NULL, NULL, NULL,
                HEARTBEAT_PRIORITY, 0, 0);

/* ── 6. Worker Thread (Event Processing via Message Queue) ────────── */
#define WORKER_STACK_SIZE 2048
#define WORKER_PRIORITY   6

struct app_event {
    uint32_t id;
    int32_t  data;
};

K_MSGQ_DEFINE(app_event_msgq, sizeof(struct app_event), 16, 4);

static void worker_thread_entry(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    LOG_INF("Worker thread started (Priority: %d)", WORKER_PRIORITY);

    struct app_event evt;
    while (1) {
        if (k_msgq_get(&app_event_msgq, &evt, K_FOREVER) == 0) {
            LOG_INF("[Worker] Event received -> ID: %u, Data: %d", evt.id, evt.data);
        }
    }
}

K_THREAD_DEFINE(worker_tid, WORKER_STACK_SIZE,
                worker_thread_entry, NULL, NULL, NULL,
                WORKER_PRIORITY, 0, 0);

/* ── 7. Shell Commands ────────────────────────────────────────────── */

static int cmd_sysinfo(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    uint32_t uptime_sec = (uint32_t)(k_uptime_get() / 1000);
    shell_print(sh, "================ ESP32-S3 Zephyr RTOS Full Stack ================");
    shell_print(sh, "  Kernel Version : %s", KERNEL_VERSION_STRING);
    shell_print(sh, "  Architecture   : Xtensa Dual-Core LX7 @ %d MHz", CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / 1000000);
    shell_print(sh, "  Board Target   : %s", CONFIG_BOARD_TARGET);
    shell_print(sh, "  System Uptime  : %u sec", uptime_sec);
    shell_print(sh, "  Wi-Fi IP       : %s", s_assigned_ip);
    shell_print(sh, "  Web Dashboard  : %s", s_has_ip ? s_assigned_ip : "Connect Wi-Fi first");
    shell_print(sh, "  Bluetooth BLE  : Active ('ESP32-S3-Zephyr') NUS Service");
    shell_print(sh, "  WS2812 RGB LED : GPIO 48 via SPI3 Driver (Mode: %d)", s_led_mode);
    shell_print(sh, "  MMAP Storage   : 128KB @ Phys 0x%08X -> Virt 0x%08X",
                mmap_storage_get_phys_addr(), mmap_storage_get_virt_addr());
    shell_print(sh, "==================================================================");
    return 0;
}

static int cmd_mmap(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_print(sh, "Usage: app mmap <info | memo <text> | dump [offset] [len]>");
        return -1;
    }

    if (strcmp(argv[1], "info") == 0) {
        const mmap_nv_header_t *hdr = mmap_storage_get_header();
        if (!hdr) {
            shell_error(sh, "Failed to read MMAP header!");
            return -1;
        }
        shell_print(sh, "================ 128KB Flash MMAP Storage ================");
        shell_print(sh, "  Magic Header : 0x%08X ('S3MM')", hdr->magic);
        shell_print(sh, "  Physical Flash: 0x%08X (Size: 128 KB)", mmap_storage_get_phys_addr());
        shell_print(sh, "  Virtual MMU  : 0x%08X (0-Copy Read)", mmap_storage_get_virt_addr());
        shell_print(sh, "  Boot Count   : %u", hdr->boot_count);
        shell_print(sh, "  Write Count  : %u", hdr->write_count);
        shell_print(sh, "  Device Tag   : %s", hdr->device_tag);
        shell_print(sh, "  User Memo    : %s", hdr->user_memo);
        shell_print(sh, "==========================================================");
    } else if (strcmp(argv[1], "memo") == 0) {
        if (argc < 3) {
            shell_print(sh, "Usage: app mmap memo <text>");
            return -1;
        }
        if (mmap_storage_save_memo(argv[2])) {
            shell_print(sh, "[OK] Saved memo to 128KB MMAP Flash: '%s'", argv[2]);
        } else {
            shell_error(sh, "Failed to write memo to flash!");
        }
    } else if (strcmp(argv[1], "dump") == 0) {
        uint32_t offset = (argc >= 3) ? (uint32_t)strtoul(argv[2], NULL, 16) : 0;
        size_t len = (argc >= 4) ? (size_t)atoi(argv[3]) : 256;
        static char dump_buf[1024];
        mmap_storage_hex_dump(offset, len, dump_buf, sizeof(dump_buf));
        shell_print(sh, "\r\n%s", dump_buf);
    } else {
        shell_error(sh, "Unknown mmap subcommand '%s'", argv[1]);
        return -1;
    }
    return 0;
}

static int cmd_led(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 4) {
        shell_print(sh, "Usage: app led <r: 0-255> <g: 0-255> <b: 0-255>");
        return -1;
    }

    uint8_t r = (uint8_t)atoi(argv[1]);
    uint8_t g = (uint8_t)atoi(argv[2]);
    uint8_t b = (uint8_t)atoi(argv[3]);

    s_led_mode = LED_MODE_SOLID;
    app_set_led_color(r, g, b);
    shell_print(sh, "[OK] Set WS2812 RGB LED color to R:%u, G:%u, B:%u", r, g, b);
    return 0;
}

static int cmd_rgb(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_print(sh, "Usage: app rgb <rainbow | pulse | off>");
        return -1;
    }

    if (strcmp(argv[1], "rainbow") == 0) {
        s_led_mode = LED_MODE_RAINBOW;
        shell_print(sh, "[OK] LED mode set to Rainbow rotation");
    } else if (strcmp(argv[1], "pulse") == 0) {
        s_led_mode = LED_MODE_PULSE;
        shell_print(sh, "[OK] LED mode set to Blue breathing pulse");
    } else if (strcmp(argv[1], "off") == 0) {
        s_led_mode = LED_MODE_OFF;
        app_set_led_color(0, 0, 0);
        shell_print(sh, "[OK] LED turned Off");
    } else {
        shell_error(sh, "Unknown pattern '%s'. Valid: rainbow, pulse, off", argv[1]);
        return -1;
    }
    return 0;
}

static int cmd_ota(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    shell_print(sh, "================ MCUboot Dual-Slot OTA Layout ================");
    shell_print(sh, "  Bootloader   : MCUboot (A/B Bank Swap with Automatic Rollback)");
    shell_print(sh, "  Slot 0 (app) : 1024 KB @ 0x00010000 (Active Running Slot)");
    shell_print(sh, "  Slot 1 (app) : 1024 KB @ 0x00110000 (Secondary Download Slot)");
    shell_print(sh, "  Scratch Area :  256 KB @ 0x00210000 (Atomic Swap Buffer)");
    shell_print(sh, "  Storage Area :   24 KB @ 0x00250000 (Non-volatile Settings)");
    shell_print(sh, "  MMAP Storage :  128 KB @ 0x00F10000 (MMU Direct Memory Map)");
    shell_print(sh, "==============================================================");
    return 0;
}

static int cmd_threads(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    shell_print(sh, "\r\n=== Active Zephyr Threads & Stack Usage ===");
    thread_analyzer_print();
    return 0;
}

static int cmd_event(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_print(sh, "Usage: app event <number>");
        return -1;
    }

    struct app_event evt;
    static uint32_t s_evt_counter = 1;
    evt.id = s_evt_counter++;
    evt.data = atoi(argv[1]);

    if (k_msgq_put(&app_event_msgq, &evt, K_NO_WAIT) == 0) {
        shell_print(sh, "[OK] Queued event ID %u with data %d", evt.id, evt.data);
    } else {
        shell_error(sh, "[Error] Message queue is full!");
    }
    return 0;
}

static int cmd_reboot(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    shell_print(sh, "Rebooting ESP32-S3 via Zephyr RTOS sys_reboot...");
    k_sleep(K_MSEC(200));
    sys_reboot(SYS_REBOOT_COLD);
    return 0;
}

static int cmd_app_wifi(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_print(sh, "Usage: app wifi <scan | connect <ssid> [password] | status | disconnect>");
        return -1;
    }

    if (strcmp(argv[1], "scan") == 0) {
        return shell_execute_cmd(sh, "wifi scan");
    } else if (strcmp(argv[1], "connect") == 0) {
        if (argc < 3) {
            shell_print(sh, "Usage: app wifi connect <ssid> [password] [key_mgmt]");
            return -1;
        }
        struct net_if *iface = net_if_get_first_wifi();
        struct wifi_connect_req_params cnx = { 0 };

        cnx.ssid = (const uint8_t *)argv[2];
        cnx.ssid_length = strlen(argv[2]);
        if (argc >= 4) {
            cnx.psk = (const uint8_t *)argv[3];
            cnx.psk_length = strlen(argv[3]);
            cnx.security = (argc >= 5) ? (enum wifi_security_type)atoi(argv[4]) : WIFI_SECURITY_TYPE_PSK;
        } else {
            cnx.security = WIFI_SECURITY_TYPE_NONE;
        }
        cnx.channel = WIFI_CHANNEL_ANY;
        cnx.timeout = SYS_FOREVER_MS;

        shell_print(sh, "[Wi-Fi] Connecting to '%s' (Sec: %d)...", argv[2], cnx.security);
        int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &cnx, sizeof(cnx));
        if (ret) {
            shell_error(sh, "[Wi-Fi] Connection request failed: %d", ret);
            return -1;
        }
        return 0;
    } else if (strcmp(argv[1], "status") == 0) {
        return shell_execute_cmd(sh, "wifi status");
    } else if (strcmp(argv[1], "disconnect") == 0) {
        return shell_execute_cmd(sh, "wifi disconnect");
    }
    shell_error(sh, "Unknown wifi sub-command '%s'", argv[1]);
    return -1;
}

static int cmd_app_eeprom(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_print(sh, "Usage: app eeprom <info | scan | test [offset] | write <offset> <text> | read <offset> [len]>");
        return -1;
    }

    const struct device *i2c_dev = DEVICE_DT_GET(DT_NODELABEL(i2c0));
    const struct device *eeprom_dev = DEVICE_DT_GET(DT_NODELABEL(eeprom0));

    if (strcmp(argv[1], "scan") == 0) {
        if (!device_is_ready(i2c_dev)) {
            shell_error(sh, "[I2C] i2c0 device not ready!");
            return -ENODEV;
        }
        shell_print(sh, "[I2C0] Scanning 0x03..0x77 (SDA=GPIO1, SCL=GPIO2)...");
        int found = 0;
        uint8_t found_addrs[16];
        char line_buf[128];
        int lpos = 0;
        int col = 0;

        for (uint8_t addr = 0x03; addr <= 0x77; addr++) {
            struct i2c_msg msgs[1];
            uint8_t dst = 0;
            msgs[0].buf = &dst;
            msgs[0].len = 0U;
            msgs[0].flags = I2C_MSG_WRITE | I2C_MSG_STOP;
            int ret = i2c_transfer(i2c_dev, &msgs[0], 1, addr);
            if (ret == 0) {
                if (found < (int)ARRAY_SIZE(found_addrs)) {
                    found_addrs[found] = addr;
                }
                found++;
                lpos += snprintf(&line_buf[lpos], sizeof(line_buf) - lpos,
                                 "%s0x%02X: OK ", (col == 0) ? "  " : "| ", addr);
            } else {
                lpos += snprintf(&line_buf[lpos], sizeof(line_buf) - lpos,
                                 "%s0x%02X:%3d ", (col == 0) ? "  " : "| ", addr, ret);
            }
            col++;
            if (col == 8 || addr == 0x77) {
                shell_print(sh, "%s", line_buf);
                lpos = 0;
                col = 0;
            }
        }
        if (found == 0) {
            shell_warn(sh, "  No I2C devices found! Check VCC(3.3V), GND, SDA(GPIO1), SCL(GPIO2).");
        } else {
            for (int i = 0; i < found && i < (int)ARRAY_SIZE(found_addrs); i++) {
                shell_print(sh, "  -> Found I2C device at 0x%02X", found_addrs[i]);
            }
            shell_print(sh, "[I2C0] Scan complete (%d device(s) found).", found);
        }
        return 0;
    }

    if (!device_is_ready(eeprom_dev)) {
        shell_error(sh, "[EEPROM] AT24C256 (0x50) device not ready!");
        return -ENODEV;
    }

    if (strcmp(argv[1], "info") == 0) {
        size_t sz = eeprom_get_size(eeprom_dev);
        shell_print(sh, "================ AT24C256 I2C EEPROM ================");
        shell_print(sh, "  Device Name  : %s (Ready)", eeprom_dev->name);
        shell_print(sh, "  I2C Bus      : %s (SDA=GPIO1, SCL=GPIO2)", i2c_dev->name);
        shell_print(sh, "  I2C Address  : 0x50 (16-bit addressing, 64B page)");
        shell_print(sh, "  Total Size   : %zu bytes (%zu KB)", sz, sz / 1024);
        shell_print(sh, "=====================================================");
        return 0;
    } else if (strcmp(argv[1], "test") == 0) {
        off_t offset = (argc >= 3) ? (off_t)strtoul(argv[2], NULL, 0) : 0;
        const char test_str[] = "AT24C256_ZEPHYR_OK_2026";
        char read_buf[sizeof(test_str)] = { 0 };

        shell_print(sh, "[EEPROM] Writing '%s' (%zu bytes) at offset 0x%04lX...",
                    test_str, sizeof(test_str), (unsigned long)offset);
        int err = eeprom_write(eeprom_dev, offset, test_str, sizeof(test_str));
        if (err) {
            shell_error(sh, "[EEPROM] Write failed (err %d)", err);
            return err;
        }

        err = eeprom_read(eeprom_dev, offset, read_buf, sizeof(read_buf));
        if (err) {
            shell_error(sh, "[EEPROM] Read failed (err %d)", err);
            return err;
        }

        if (memcmp(test_str, read_buf, sizeof(test_str)) == 0) {
            shell_print(sh, "[OK] Readback matched: '%s'", read_buf);
            return 0;
        } else {
            shell_error(sh, "[FAIL] Readback mismatch!");
            shell_hexdump(sh, (const uint8_t *)read_buf, sizeof(read_buf));
            return -EIO;
        }
    } else if (strcmp(argv[1], "write") == 0) {
        if (argc < 4) {
            shell_print(sh, "Usage: app eeprom write <offset> <text>");
            return -1;
        }
        off_t offset = (off_t)strtoul(argv[2], NULL, 0);
        char write_buf[128] = { 0 };
        size_t pos = 0;
        for (size_t i = 3; i < argc && pos < sizeof(write_buf) - 1; i++) {
            if (i > 3 && pos < sizeof(write_buf) - 1) {
                write_buf[pos++] = ' ';
            }
            size_t alen = strlen(argv[i]);
            size_t copy = MIN(alen, sizeof(write_buf) - 1 - pos);
            memcpy(&write_buf[pos], argv[i], copy);
            pos += copy;
        }
        write_buf[pos++] = '\0';

        int err = eeprom_write(eeprom_dev, offset, write_buf, pos);
        if (err) {
            shell_error(sh, "[EEPROM] Write failed at 0x%04lX (err %d)", (unsigned long)offset, err);
            return err;
        }
        shell_print(sh, "[OK] Wrote %zu bytes at 0x%04lX: '%s'", pos, (unsigned long)offset, write_buf);
        return 0;
    } else if (strcmp(argv[1], "read") == 0) {
        if (argc < 3) {
            shell_print(sh, "Usage: app eeprom read <offset> [len]");
            return -1;
        }
        off_t offset = (off_t)strtoul(argv[2], NULL, 0);
        size_t len = (argc >= 4) ? (size_t)strtoul(argv[3], NULL, 0) : 32;
        if (len == 0 || len > 256) {
            len = 256;
        }
        uint8_t buf[256];
        int err = eeprom_read(eeprom_dev, offset, buf, len);
        if (err) {
            shell_error(sh, "[EEPROM] Read failed at 0x%04lX (err %d)", (unsigned long)offset, err);
            return err;
        }
        shell_print(sh, "[EEPROM] Read %zu bytes from 0x%04lX:", len, (unsigned long)offset);
        shell_hexdump(sh, buf, len);
        return 0;
    }

    shell_error(sh, "Unknown eeprom subcommand '%s'", argv[1]);
    return -1;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_app,
    SHELL_CMD(sysinfo, NULL, "Show ESP32-S3 Zephyr system info", cmd_sysinfo),
    SHELL_CMD(wifi,    NULL, "Wi-Fi control (app wifi connect <ssid> [pass] | scan)", cmd_app_wifi),
    SHELL_CMD(mmap,    NULL, "MMAP storage (app mmap info|memo|dump)", cmd_mmap),
    SHELL_CMD(eeprom,  NULL, "AT24C256 I2C EEPROM (app eeprom info|scan|test|write|read)", cmd_app_eeprom),
    SHELL_CMD(led,     NULL, "Set WS2812 LED color (app led <r> <g> <b>)", cmd_led),
    SHELL_CMD(rgb,     NULL, "Set LED mode (app rgb <rainbow|pulse|off>)", cmd_rgb),
    SHELL_CMD(ota,     NULL, "Show MCUboot OTA flash layout", cmd_ota),
    SHELL_CMD(threads, NULL, "List running threads & stack usage", cmd_threads),
    SHELL_CMD(event,   NULL, "Send event to worker thread (event <val>)", cmd_event),
    SHELL_CMD(reboot,  NULL, "Software reset ESP32-S3", cmd_reboot),
    SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(app, &sub_app, "ESP32-S3 Zephyr Application Commands", NULL);

/* ── Main Entry Point ────────────────────────────────────────────── */

int main(void)
{
    LOG_INF("==================================================");
    LOG_INF("   ESP32-S3 Zephyr RTOS Full-Stack Firmware      ");
    LOG_INF("   Kernel: %s | Board: %s", KERNEL_VERSION_STRING, CONFIG_BOARD_TARGET);
    LOG_INF("==================================================");

    /* 1. WS2812 RGB LED */
#if DT_NODE_HAS_STATUS(STRIP_NODE, okay)
    if (device_is_ready(strip)) {
        LOG_INF("WS2812 RGB LED (GPIO 48) initialized successfully!");
    } else {
        LOG_WRN("WS2812 RGB LED device not ready");
    }
#endif

    /* 2. MMAP 128KB Flash Storage (Hardware MMU) */
    mmap_storage_init();

    /* 3. Bluetooth BLE & NUS */
    init_bluetooth();

    /* 4. Wi-Fi DHCP Event Listener */
    init_wifi_events();

    LOG_INF("Zephyr Kernel initialized successfully!");
    LOG_INF("Interactive shell is ready on UART console (115200 bps).");
    LOG_INF("Type 'help' or 'app sysinfo' in serial monitor.");
    LOG_INF("Use 'app mmap info' or 'app mmap dump' to inspect Flash MMAP.");

    return 0;
}
