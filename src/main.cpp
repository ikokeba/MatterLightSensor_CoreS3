#include <M5Unified.h>
#include <Matter.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <esp_log.h>
#include <WiFi.h>
#include "secret.h"

// Matterエンドポイントの定義
MatterTemperatureSensor matter_temperature_sensor;
String g_matter_code;
String g_wifi_status;
IPAddress g_wifi_ip;
bool g_is_commissioned = false;
bool g_bh1750_ready = false;
uint32_t g_bh1750_last_init_ms = 0;
uint8_t g_bh1750_addr = 0x00;
bool g_commissioning_active = false;
uint32_t g_commissioning_end_ms = 0;
uint32_t g_commissioning_next_countdown_ms = 0;

// BH1750のI2C設定（CoreS3のGrove Port A: SDA=GPIO2, SCL=GPIO1）
static constexpr uint8_t BH1750_I2C_ADDR_LOW = 0x23;
static constexpr uint8_t BH1750_I2C_ADDR_HIGH = 0x5C;
static constexpr uint8_t BH1750_POWER_ON = 0x01;
static constexpr uint8_t BH1750_RESET = 0x07;
static constexpr uint8_t BH1750_CONT_H_RES = 0x10;
static constexpr uint32_t BH1750_I2C_FREQ = 50000;

static constexpr uint32_t COMMISSIONING_WINDOW_MS = 180000;
static constexpr uint32_t UART_COUNTDOWN_INTERVAL_MS = 30000;
static constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 10000;
static constexpr uint32_t BH1750_RETRY_INTERVAL_MS = 2000;

static bool writeBh1750Command(uint8_t addr, uint8_t command) {
    if (!M5.Ex_I2C.start(addr, false, BH1750_I2C_FREQ)) {
        return false;
    }
    if (!M5.Ex_I2C.write(command)) {
        M5.Ex_I2C.stop();
        return false;
    }
    return M5.Ex_I2C.stop();
}

static bool readBh1750Lux(uint8_t addr, float &lux) {
    if (!M5.Ex_I2C.start(addr, true, BH1750_I2C_FREQ)) {
        return false;
    }
    uint8_t buf[2] = {};
    if (!M5.Ex_I2C.read(buf, 2, true)) {
        M5.Ex_I2C.stop();
        return false;
    }
    if (!M5.Ex_I2C.stop()) {
        return false;
    }

    const uint16_t raw = (static_cast<uint16_t>(buf[0]) << 8) | buf[1];
    lux = raw / 1.2f;
    return true;
}

static uint8_t detectBh1750Address() {
    if (M5.Ex_I2C.scanID(BH1750_I2C_ADDR_LOW, BH1750_I2C_FREQ)) {
        return BH1750_I2C_ADDR_LOW;
    }
    if (M5.Ex_I2C.scanID(BH1750_I2C_ADDR_HIGH, BH1750_I2C_FREQ)) {
        return BH1750_I2C_ADDR_HIGH;
    }
    return 0x00;
}

static void scanI2CBus() {
    Serial.println("I2C scan start");
    bool found = false;
    for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
        if (M5.Ex_I2C.scanID(addr, BH1750_I2C_FREQ)) {
            Serial.printf("I2C found: 0x%02X\n", addr);
            found = true;
        }
    }
    if (!found) {
        Serial.println("I2C scan: no devices found");
    }
    Serial.println("I2C scan end");
}

static bool initBh1750() {
    M5.Ex_I2C.release();
    if (!M5.Ex_I2C.begin(I2C_NUM_0, 2, 1)) {
        Serial.println("BH1750 I2C begin failed");
        return false;
    }
    delay(10);
    g_bh1750_addr = detectBh1750Address();
    if (g_bh1750_addr == 0x00) {
        Serial.println("BH1750 address not found");
        scanI2CBus();
        return false;
    }
    if (!writeBh1750Command(g_bh1750_addr, BH1750_POWER_ON)) {
        return false;
    }
    if (!writeBh1750Command(g_bh1750_addr, BH1750_RESET)) {
        return false;
    }
    if (!writeBh1750Command(g_bh1750_addr, BH1750_CONT_H_RES)) {
        return false;
    }
    g_bh1750_last_init_ms = millis();
    return true;
}

static double clampLuxToTemperature(float lux) {
    const float scaled = lux * 0.1f;
    if (scaled < 0.0f) {
        return 0.0;
    }
    if (scaled > 327.67f) {
        return 327.67;
    }
    return static_cast<double>(scaled);
}

static bool isCommissioningWindowOpen() {
    chip::CommissioningWindowManager &commissionMgr =
        chip::Server::GetInstance().GetCommissioningWindowManager();
    return commissionMgr.IsCommissioningWindowOpen();
}

static bool openCommissioningWindow(uint32_t timeout_ms) {
    chip::CommissioningWindowManager &commissionMgr =
        chip::Server::GetInstance().GetCommissioningWindowManager();
    if (commissionMgr.IsCommissioningWindowOpen()) {
        commissionMgr.CloseCommissioningWindow();
    }
    const chip::System::Clock::Seconds32 timeout_seconds(timeout_ms / 1000);
    const CHIP_ERROR err = commissionMgr.OpenBasicCommissioningWindow(
        timeout_seconds, chip::CommissioningWindowAdvertisement::kAllSupported);
    if (err != CHIP_NO_ERROR) {
        Serial.println("Failed to open commissioning window");
        return false;
    }
    return true;
}

static void startCommissioningCountdown(uint32_t now_ms) {
    g_commissioning_active = true;
    g_commissioning_end_ms = now_ms + COMMISSIONING_WINDOW_MS;
    g_commissioning_next_countdown_ms = now_ms;
}

static void updateCommissioningCountdown(uint32_t now_ms) {
    if (!g_commissioning_active) {
        return;
    }
    if (Matter.isDeviceCommissioned()) {
        g_commissioning_active = false;
        return;
    }
    if (now_ms >= g_commissioning_end_ms) {
        g_commissioning_active = false;
        Serial.println("Commissioning window closed");
        return;
    }
    if (now_ms >= g_commissioning_next_countdown_ms) {
        const uint32_t remaining_ms = g_commissioning_end_ms - now_ms;
        const uint32_t remaining_s = (remaining_ms + 999) / 1000;
        Serial.printf("Commissioning countdown: %lus\n", static_cast<unsigned long>(remaining_s));
        g_commissioning_next_countdown_ms = now_ms + UART_COUNTDOWN_INTERVAL_MS;
    }
}

static void printUartHelp() {
    Serial.println("UART commands:");
    Serial.println("  P + newline: Open commissioning window (if not commissioned)");
    Serial.println("  D + newline: Decommission (factory reset)");
}

static void handleUartCommand(const String &command, uint32_t now_ms) {
    if (command == "P" || command == "p") {
        if (Matter.isDeviceCommissioned()) {
            return;
        }
        g_matter_code = Matter.getManualPairingCode().c_str();
        Serial.printf("Manual Pairing Code: %s\n", g_matter_code.c_str());
        if (openCommissioningWindow(COMMISSIONING_WINDOW_MS)) {
            Serial.println("Commissioning window opened (180s)");
            startCommissioningCountdown(now_ms);
        }
        return;
    }
    if (command == "D" || command == "d") {
        Serial.println("Decommissioning...");
        Matter.decommission();
        return;
    }
    if (!command.isEmpty()) {
        printUartHelp();
    }
}

static void handleUartInput(uint32_t now_ms) {
    static String uart_buffer;
    while (Serial.available() > 0) {
        const char c = static_cast<char>(Serial.read());
        if (c == '\r') {
            continue;
        }
        if (uart_buffer.isEmpty() && (c == 'P' || c == 'p')) {
            handleUartCommand("P", now_ms);
            continue;
        }
        if (uart_buffer.isEmpty() && (c == 'D' || c == 'd')) {
            handleUartCommand("D", now_ms);
            continue;
        }
        if (c == '\n') {
            if (!uart_buffer.isEmpty()) {
                handleUartCommand(uart_buffer, now_ms);
                uart_buffer.clear();
            }
            continue;
        }
        if (uart_buffer.length() < 32) {
            uart_buffer += c;
        }
    }
}

void setup() {
    auto cfg = M5.config();
    M5.begin(cfg);
    Serial.begin(115200);
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("wifi_init", ESP_LOG_NONE);
    esp_log_level_set("chip", ESP_LOG_NONE);

    // Wi-Fi接続
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    uint32_t wifi_wait_start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - wifi_wait_start) < 15000) {
        delay(200);
    }
    if (WiFi.status() == WL_CONNECTED) {
        g_wifi_status = "CONNECTED";
        g_wifi_ip = WiFi.localIP();
    } else {
        g_wifi_status = "DISCONNECTED";
    }

    // BH1750初期化（Grove Port A）
    g_bh1750_ready = initBh1750();
    if (!g_bh1750_ready) {
        Serial.println("BH1750 init failed");
    }

    // 1. 温度センサーエンドポイントの開始（Matter開始前に登録）
    if (!matter_temperature_sensor.begin()) {
        Serial.println("Matter Temperature Sensor initialization failed");
    }

    // 2. Matterの初期化
    // デバイス名や識別IDはAlexaアプリ上での認識に使用されます
    Matter.begin();

    // 2. ペアリング情報の表示（シリアルモニタで確認）
    g_matter_code = Matter.getManualPairingCode().c_str();
    g_is_commissioned = Matter.isDeviceCommissioned();
    Serial.println("--- Matter Commissioning Info ---");
    Serial.printf("Manual Pairing Code: %s\n", g_matter_code.c_str());
    Serial.printf("Commissioned: %s\n", g_is_commissioned ? "YES" : "NO");
    Serial.printf("QR Code URL: %s\n", Matter.getOnboardingQRCodeUrl().c_str());
    Serial.println("---------------------------------");

    // CoreS3の画面初期設定
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(WHITE, BLACK);
    M5.Display.setCursor(0, 0);
    M5.Display.printf("Matter Code: %s\n", g_matter_code.c_str());
    M5.Display.printf("Commissioned: %s\n", g_is_commissioned ? "YES" : "NO");
}

void loop() {
    M5.update();

    static uint32_t last_update_ms = 0;
    static uint32_t last_wifi_retry_ms = 0;
    const uint32_t now = millis();

    handleUartInput(now);
    updateCommissioningCountdown(now);

    if (now - last_update_ms < 1000) {
        return;
    }
    last_update_ms = now;

    if (WiFi.status() != WL_CONNECTED) {
        if (now - last_wifi_retry_ms >= WIFI_RETRY_INTERVAL_MS) {
            last_wifi_retry_ms = now;
            WiFi.disconnect();
            WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        }
        g_wifi_status = "DISCONNECTED";
    } else {
        g_wifi_status = "CONNECTED";
        g_wifi_ip = WiFi.localIP();
    }

    if (!g_bh1750_ready && (now - g_bh1750_last_init_ms) >= BH1750_RETRY_INTERVAL_MS) {
        g_bh1750_ready = initBh1750();
    }

    float lux = 0.0f;
    const bool read_ok = g_bh1750_ready && readBh1750Lux(g_bh1750_addr, lux);
    if (!read_ok) {
        Serial.println("BH1750 read failed");
        g_bh1750_ready = false;
    }

    if (read_ok) {
        const double temperature_value = clampLuxToTemperature(lux);
        matter_temperature_sensor.setTemperature(temperature_value);
    }

    M5.Display.fillScreen(BLACK);
    M5.Display.setCursor(0, 0);
    g_is_commissioned = Matter.isDeviceCommissioned();
    M5.Display.printf("Matter Code: %s\n", g_matter_code.c_str());
    M5.Display.printf("Commissioned: %s\n", g_is_commissioned ? "YES" : "NO");
    const bool pairing_open = isCommissioningWindowOpen();
    M5.Display.printf("Pairing: %s\n", pairing_open ? "OPEN" : "CLOSED");
    M5.Display.printf("WiFi: %s\n", g_wifi_status.c_str());
    if (g_wifi_status == "CONNECTED") {
        M5.Display.printf("IP: %s\n", g_wifi_ip.toString().c_str());
    }
    if (g_bh1750_ready) {
        M5.Display.printf("BH1750: 0x%02X\n", g_bh1750_addr);
    } else {
        M5.Display.printf("BH1750: --\n");
    }
    if (read_ok) {
        M5.Display.printf("Analog: %.1f\n", lux);
    } else {
        M5.Display.printf("Analog: --\n");
    }
    if (read_ok) {
        M5.Display.printf("Temp: %.1f\n", matter_temperature_sensor.getTemperature());
    } else {
        M5.Display.printf("Temp: --\n");
    }
}
