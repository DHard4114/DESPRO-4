/**
 * =========================================================================================
 * Smart-Sanitation eSOS — FIRMWARE INTEGRASI NODE WC (ESP32 DevKit V1)
 * Subsystem    : Node WC (Bilik Sanitasi) — Integrasi Sensor, Aktuator Servo, & LoRa
 * Project      : Desain Proyek 2 (Kelompok 4 FTUI - Gasal 2026/2027)
 * Target Board : DOIT ESP32 DevKit V1 (ESP32-WROOM-32, Dual-Core Xtensa LX6)
 * Sensors      : 
 *   - Winsen MQ-137 (Ammonia / NH3)  -> GPIO32 (ADC1_CH4)
 *   - Winsen MQ-136 (H2S)            -> GPIO33 (ADC1_CH5)
 *   - JSN-SR04T (Ultrasonic Tank)    -> TRIG GPIO13, ECHO GPIO12 (Tinggi tangki: 13.5 cm)
 *   - Tombol Darurat SOS             -> GPIO27 (Input Pull-up, respons cepat 100 ms)
 *   - Tegangan Baterai               -> Dipantau via display LCD SCC (GPIO34 tidak digunakan)
 * Actuator     : 
 *   - Mini Servo Kunci Pintu MG90S 360° -> GPIO26 (PWM via ESP32Servo / FreeRTOS TaskActuator)
 * Transceiver  : Ai-Thinker Ra-02 (Semtech SX1278, 433.175 MHz) -> SPI Hardware
 * Framework    : Arduino-ESP32 v2.0.17 (ESP-IDF v4.4) + Native Espressif FreeRTOS
 *
 * ARSITEKTUR KERNEL FREERTOS
 * -----------------------------------------------------------------------------------------
 * 1. TaskSensors  (Core 0, Prioritas 1): Akuisisi periodik sensor gas MQ, ultrasonik, baterai, & SOS.
 * 2. TaskActuator (Core 0, Prioritas 2): Pengendali event-driven aktuator servo kunci/katup via antrean.
 * 3. TaskLoRaTx   (Core 1, Prioritas 3): Transmisi uplink telemetri 34-byte & jendela dengar downlink 10-byte.
 * 4. Antrean Komunikasi Antar-Task:
 *    - xQueueSensorData : Mengalirkan TelemetryPayload dari TaskSensors ke TaskLoRaTx.
 *    - xQueueActuatorCmd: Mengalirkan ActuatorCommand (dari Downlink LoRa / SOS lokal) ke TaskActuator.
 * =========================================================================================
 */

#include <Arduino.h>
#include <SPI.h>
#include <Preferences.h>
#include <RadioLib.h>
#include <NewPing.h>
#include <ESP32Servo.h>
#include <math.h>
#include "config.h"

#ifdef IS_NODE_WC

// =========================================================================================
// 1. STRUKTUR PERSISTENSI NVS UNTUK SENSOR MQ (Schema v2)
// =========================================================================================
#define NVS_MQ_NAMESPACE        "mq_cal"
#define NVS_MQ_BLOB_KEY         "mq_rec"
#define NVS_MQ_MAGIC            0x4D513032  // ASCII 'MQ02'
#define NVS_MQ_VERSION          2

struct __attribute__((packed)) MQChannelRecord {
    float r_top_ohm;
    float r_bottom_ohm;
    float divider_k;
    float rl_nominal_ohm;
    float r0_clean_air_ohm;
    uint8_t is_divider_valid;
    uint8_t is_rl_valid;
    uint8_t is_r0_valid;
    uint8_t reserved;
};

struct __attribute__((packed)) MQNVSRecord {
    uint32_t magic;
    uint16_t schema_version;
    uint16_t reserved;
    MQChannelRecord ch137;
    MQChannelRecord ch136;
    uint32_t crc32;
};

// Parameter aktif sensor gas di RAM
static float g_r_top_137 = 0.0f;
static float g_r_bottom_137 = 0.0f;
static float g_k_137 = 0.0f;
static float g_rl_137 = 0.0f;
static float g_r0_137 = -1.0f;
static bool  g_div_valid_137 = false;
static bool  g_rl_valid_137 = false;
static bool  g_r0_valid_137 = false;

static float g_r_top_136 = 0.0f;
static float g_r_bottom_136 = 0.0f;
static float g_k_136 = 0.0f;
static float g_rl_136 = 0.0f;
static float g_r0_136 = -1.0f;
static bool  g_div_valid_136 = false;
static bool  g_rl_valid_136 = false;
static bool  g_r0_valid_136 = false;

// Tegangan loop nominal sensor gas (Winsen MQ Manual v1.6: Vc = 5.0V +/- 0.1V DC)
#define V_LOOP_SUPPLY_VOLTS     5.00f

// Helper Validasi Terpadu (Konsisten dengan Standalone Test)
static bool validateDivider(float r_top, float r_bottom, float* out_k) {
    if (!isfinite(r_top) || !isfinite(r_bottom) || 
        r_top < 100.0f || r_top > 10000000.0f || 
        r_bottom < 100.0f || r_bottom > 10000000.0f) {
        return false;
    }
    float sum = r_top + r_bottom;
    if (sum <= 0.0f) return false;
    float k = r_bottom / sum;
    if (k < 0.1000f || k > 0.6600f) return false;
    if (out_k != NULL) *out_k = k;
    return true;
}

static bool validateRL(float rl) {
    return (isfinite(rl) && rl >= 100.0f && rl <= 1000000.0f);
}

static bool validateR0(float r0) {
    return (isfinite(r0) && r0 >= 100.0f && r0 <= 10000000.0f);
}

// CRC32 IEEE 802.3
static uint32_t calculateCRC32(const uint8_t* data, size_t length) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (uint8_t j = 0; j < 8; j++) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xEDB88320;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ 0xFFFFFFFF;
}

// Memuat kalibrasi MQ dari NVS Flash dengan validasi terpadu
static void loadMQCalibration() {
    Preferences prefs;
    if (!prefs.begin(NVS_MQ_NAMESPACE, true)) {
        Serial.println(F("[NVS] Namespace 'mq_cal' tidak ditemukan. Menjalankan mode sirkuit belum terkonfirmasi."));
        return;
    }

    if (prefs.isKey(NVS_MQ_BLOB_KEY)) {
        MQNVSRecord rec;
        size_t read_bytes = prefs.getBytes(NVS_MQ_BLOB_KEY, &rec, sizeof(rec));
        if (read_bytes == sizeof(rec)) {
            uint32_t expected_crc = calculateCRC32((const uint8_t*)&rec, offsetof(MQNVSRecord, crc32));
            if (rec.magic == NVS_MQ_MAGIC && rec.schema_version == NVS_MQ_VERSION && rec.crc32 == expected_crc) {
                float k137 = 0.0f;
                if (rec.ch137.is_divider_valid && validateDivider(rec.ch137.r_top_ohm, rec.ch137.r_bottom_ohm, &k137)) {
                    g_r_top_137 = rec.ch137.r_top_ohm;
                    g_r_bottom_137 = rec.ch137.r_bottom_ohm;
                    g_k_137 = k137;
                    g_div_valid_137 = true;
                }
                if (rec.ch137.is_rl_valid && validateRL(rec.ch137.rl_nominal_ohm)) {
                    g_rl_137 = rec.ch137.rl_nominal_ohm;
                    g_rl_valid_137 = true;
                }
                if (rec.ch137.is_r0_valid && g_div_valid_137 && g_rl_valid_137 && validateR0(rec.ch137.r0_clean_air_ohm)) {
                    g_r0_137 = rec.ch137.r0_clean_air_ohm;
                    g_r0_valid_137 = true;
                }

                float k136 = 0.0f;
                if (rec.ch136.is_divider_valid && validateDivider(rec.ch136.r_top_ohm, rec.ch136.r_bottom_ohm, &k136)) {
                    g_r_top_136 = rec.ch136.r_top_ohm;
                    g_r_bottom_136 = rec.ch136.r_bottom_ohm;
                    g_k_136 = k136;
                    g_div_valid_136 = true;
                }
                if (rec.ch136.is_rl_valid && validateRL(rec.ch136.rl_nominal_ohm)) {
                    g_rl_136 = rec.ch136.rl_nominal_ohm;
                    g_rl_valid_136 = true;
                }
                if (rec.ch136.is_r0_valid && g_div_valid_136 && g_rl_valid_136 && validateR0(rec.ch136.r0_clean_air_ohm)) {
                    g_r0_136 = rec.ch136.r0_clean_air_ohm;
                    g_r0_valid_136 = true;
                }

                Serial.printf("[NVS] Kalibrasi MQ dimuat: MQ137(div=%s, RL=%s, R0=%.1f [%s]) | MQ136(div=%s, RL=%s, R0=%.1f [%s])\n",
                              g_div_valid_137 ? "OK" : "NO", g_rl_valid_137 ? "OK" : "NO", g_r0_137, g_r0_valid_137 ? "SAH" : "BELUM",
                              g_div_valid_136 ? "OK" : "NO", g_rl_valid_136 ? "OK" : "NO", g_r0_136, g_r0_valid_136 ? "SAH" : "BELUM");
            } else {
                Serial.println(F("[NVS] Data kalibrasi MQ korup (CRC mismatch). Menjalankan mode sirkuit belum terkonfirmasi."));
            }
        }
    } else {
        Serial.println(F("[NVS] Belum ada rekaman kalibrasi MQ di flash. Menjalankan mode diagnostik awal."));
    }
    prefs.end();
}

// =========================================================================================
// 2. KONSTANTA PERINTAH AKTUATOR SERVO & INSTANSIASI PERANGKAT KERAS
// =========================================================================================
// Definisi Command ID Sesuai Kontrak Sistem
#define CMD_LOCK_DOOR         1   // Kunci Pintu Bilik WC (Sudut default: 90 deg)
#define CMD_UNLOCK_DOOR       2   // Buka Kunci Pintu Bilik WC (Sudut default: 0 deg)
#define CMD_FLUSH             3   // Siram Katup Otomatis (Buka 90 deg, tahan 2.5s, tutup 0 deg)
#define CMD_DIRECT_ANGLE      4   // Setel Sudut Servo Langsung (0 - 180 deg via parameter)

#define SERVO_ANGLE_UNLOCKED  0   // Posisi Netral / Kunci Terbuka
#define SERVO_ANGLE_LOCKED   90   // Posisi Kunci Tertutup
#define SERVO_ANGLE_FLUSH    90   // Posisi Flush

// Parameter Mini Servo MG90S 360° Continuous Rotation (GPIO 26):
// Memakai wake-up STOP 60 ms + kecepatan penuh konstan (2000/1000 us) + rem STOP 100 ms agar
// sudut putar kiri/kanan jauh lebih konsisten dibanding kecepatan rendah dekat deadband.
#define MG90S_PWM_STOP_US    1500 // Titik berhenti total
#define MG90S_PWM_RIGHT_US   2000 // Putar KANAN (Kunci Pintu) — tukar dengan 1000 jika arah fisik terbalik
#define MG90S_PWM_LEFT_US    1000 // Putar KIRI  (Buka Kunci)  — tukar dengan 2000 jika arah fisik terbalik
#define MG90S_TURN_90_MS      260 // Durasi putar ~90 derajat pada kecepatan penuh (perbesar bila masih kurang jauh)
#define MG90S_WAKEUP_MS        60 // Stabilisasi IC servo sebelum mulai berputar
#define MG90S_BRAKE_MS        100 // Rem aktif di 1500 us sebelum PWM didetach

// Handle Antrean FreeRTOS
static QueueHandle_t xQueueSensorData = NULL;
static QueueHandle_t xQueueActuatorCmd = NULL;

// Objek Radio SX1278 (Hardware SPI Bus 250 kHz; reset hardware 20ms/100ms dilakukan manual di setup()
// sehingga parameter rst RadioLib diisi RADIOLIB_NC agar tidak tertimpa reset 5ms yang terlalu singkat)
#define LORA_SPI_CLOCK_HZ     250000
static SX1278 radio = new Module(PIN_LORA_NSS, PIN_LORA_DIO0, RADIOLIB_NC, RADIOLIB_NC, SPI, SPISettings(LORA_SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));

// Objek Sensor Ultrasonik JSN-SR04T (Rentang ukur maksimum: 400 cm)
static NewPing sonar(PIN_TRIG_US, PIN_ECHO_US, 400);

// Objek Aktuator Servo MG90S 360° (ESP32Servo)
static Servo g_servo_actuator;
static volatile bool g_door_locked = false; // State agar kunci/buka tidak pernah mutar dobel

// Sequence Number Global Telemetri
static uint32_t g_telemetry_seq = 0;

// Task Handles
static TaskHandle_t xHandleTaskSensors = NULL;
static TaskHandle_t xHandleTaskLoRaTx = NULL;
static TaskHandle_t xHandleTaskActuator = NULL;

// Status Rangkaian Sensor Gas
enum SensorCircuitStatus {
    CIRCUIT_OK,
    CIRCUIT_UNCONFIRMED,
    CIRCUIT_SIGNAL_INVALID,
    CIRCUIT_RL_UNCONFIGURED
};

// =========================================================================================
// 3. FUNGSI PEMBACAAN DAN REKONSTRUKSI SENSOR GAS MQ
// =========================================================================================
static float sampleAndCalculateRs(uint8_t pin, bool use_divider, float r_top, float r_bottom, float k,
                                  bool rl_valid, float rl_nominal, float* out_v_pin_mv, float* out_v_ao_mv,
                                  SensorCircuitStatus* out_status = NULL) {
    const int SAMPLES = 8;
    uint32_t mv_sum = 0;

    for (int i = 0; i < SAMPLES; i++) {
        mv_sum += (uint32_t)analogReadMilliVolts(pin);
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    float v_pin_mv = (float)mv_sum / (float)SAMPLES;
    if (out_v_pin_mv != NULL) *out_v_pin_mv = v_pin_mv;

    // Mode Direct AO (tanpa voltage divider eksternal): V_AO = V_pin langsung & RL = rl_nominal murni
    float v_ao_mv = v_pin_mv;
    float rl_eff  = rl_nominal;

    if (use_divider) {
        if (k <= 0.05f) {
            if (out_v_ao_mv != NULL) *out_v_ao_mv = -1.0f;
            if (out_status != NULL) *out_status = CIRCUIT_UNCONFIRMED;
            return -1.0f;
        }
        v_ao_mv = v_pin_mv / k;
        float r_divider_total = r_top + r_bottom;
        rl_eff = (rl_nominal * r_divider_total) / (rl_nominal + r_divider_total);
    }

    if (out_v_ao_mv != NULL) *out_v_ao_mv = v_ao_mv;

    if (v_ao_mv < 50.0f || v_ao_mv >= (V_LOOP_SUPPLY_VOLTS * 1000.0f - 50.0f)) {
        if (out_status != NULL) *out_status = CIRCUIT_SIGNAL_INVALID;
        return -1.0f;
    }

    if (!rl_valid || rl_nominal < 100.0f) {
        if (out_status != NULL) *out_status = CIRCUIT_RL_UNCONFIGURED;
        return -1.0f;
    }

    float v_ao_volts = v_ao_mv / 1000.0f;
    float rs = ((V_LOOP_SUPPLY_VOLTS / v_ao_volts) - 1.0f) * rl_eff;

    if (isfinite(rs) && rs > 0.0f) {
        if (out_status != NULL) *out_status = CIRCUIT_OK;
        return rs;
    } else {
        if (out_status != NULL) *out_status = CIRCUIT_SIGNAL_INVALID;
        return -1.0f;
    }
}

// =========================================================================================
// 4. PENGENDALI HARDWARE SERVO MG90S 360° (Kiri = Buka, Kanan = Kunci, Rem Aktif)
// =========================================================================================
static void spinServo360(uint16_t pulse_us, uint16_t duration_ms, const char* action_label) {
    Serial.printf("[SERVO MG90S] %s: GPIO %d | %u us selama %u ms...\n",
                  action_label, PIN_SERVO, (unsigned int)pulse_us, (unsigned int)duration_ms);

    if (!g_servo_actuator.attached()) {
        g_servo_actuator.setPeriodHertz(50);
        g_servo_actuator.attach(PIN_SERVO, 500, 2500);
    }

    // 1. Bangunkan IC servo di titik STOP (1500 us) dulu agar tidak ada jitter startup
    g_servo_actuator.writeMicroseconds(MG90S_PWM_STOP_US);
    vTaskDelay(pdMS_TO_TICKS(MG90S_WAKEUP_MS));

    // 2. Putar kiri (1000 us) atau kanan (2000 us) dengan durasi terukur
    g_servo_actuator.writeMicroseconds(pulse_us);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));

    // 3. Rem aktif di 1500 us sebelum PWM didetach
    g_servo_actuator.writeMicroseconds(MG90S_PWM_STOP_US);
    vTaskDelay(pdMS_TO_TICKS(MG90S_BRAKE_MS));
    g_servo_actuator.detach();

    Serial.printf("[SERVO MG90S OK] %s selesai (STOP + detach).\n", action_label);
}

static void lockDoorMG90S() {
    if (g_door_locked) {
        Serial.println(F("[SERVO MG90S] Pintu sudah TERKUNCI (tidak diputar dobel)."));
        return;
    }
    spinServo360(MG90S_PWM_RIGHT_US, MG90S_TURN_90_MS, "KUNCI / PUTAR KANAN");
    g_door_locked = true;
}

static void unlockDoorMG90S() {
    if (!g_door_locked) {
        Serial.println(F("[SERVO MG90S] Pintu sudah TERBUKA (tidak diputar dobel)."));
        return;
    }
    spinServo360(MG90S_PWM_LEFT_US, MG90S_TURN_90_MS, "BUKA / PUTAR KIRI");
    g_door_locked = false;
}

// Helper Enqueue Perintah Aktuator (Thread-Safe untuk Dipanggil dari Task Manapun)
static bool enqueueActuatorCommand(uint8_t command_id, uint8_t parameter) {
    if (xQueueActuatorCmd == NULL) return false;
    ActuatorCommand cmd;
    memset(&cmd, 0, sizeof(ActuatorCommand));
    strncpy(cmd.node_code, NODE_CODE, sizeof(cmd.node_code) - 1);
    cmd.command_id = command_id;
    cmd.parameter = parameter;
    return (xQueueSend(xQueueActuatorCmd, &cmd, pdMS_TO_TICKS(100)) == pdTRUE);
}

// =========================================================================================
// 5. TASK 1: PEMBACAAN SELURUH SUBSISTEM SENSOR (CORE 0, PRIORITAS 1)
// =========================================================================================
void vTaskSensors(void *pvParameters) {
    (void)pvParameters;

    // Konfigurasi ADC1 untuk sensor gas MQ (GPIO32, GPIO33)
    // GPIO34 (baterai) tidak digunakan karena pemantauan baterai memakai display LCD SCC
    analogReadResolution(12);
    analogSetPinAttenuation(PIN_MQ137_AO, ADC_11db);
    analogSetPinAttenuation(PIN_MQ136_AO, ADC_11db);

    // Memuat konfigurasi kalibrasi MQ dari flash NVS
    loadMQCalibration();

    bool sos_triggered_immediate = false;

    for (;;) {
        TelemetryPayload payload;
        memset(&payload, 0, sizeof(TelemetryPayload));

        payload.schema_version = 1;
        strncpy(payload.node_code, NODE_CODE, sizeof(payload.node_code) - 1);
        payload.sequence_no = ++g_telemetry_seq;
        payload.uptime_seconds = (uint32_t)(millis() / 1000);

        // -------------------------------------------------------------
        // A. PENGUKURAN SENSOR ULTRASONIK (LEVEL AIR TANGKI 13.5 CM + OFFSET 25 CM)
        // -------------------------------------------------------------
        unsigned int dist = sonar.ping_cm();
        const float SENSOR_TO_BOTTOM_CM = TANK_HEIGHT_CM + SENSOR_OFFSET_ABOVE_CM;

        if (dist == 0) {
            payload.water_level_cm = -1.0f;
            Serial.println(F("[SENSOR US] JSN-SR04T: [NO_ECHO / OUT_OF_RANGE] (Level Air: -1.0 cm)"));
        } else if (dist < US_BLIND_ZONE_FULL_CM) {
            payload.water_level_cm = TANK_HEIGHT_CM;
            Serial.printf("[SENSOR US] JSN-SR04T: Jarak %u cm (<%u cm Batas Penuh) | Level Air: %.1f / %.1f cm\n",
                          dist, (unsigned int)US_BLIND_ZONE_FULL_CM, payload.water_level_cm, TANK_HEIGHT_CM);
        } else {
            float level_air = SENSOR_TO_BOTTOM_CM - (float)dist;
            if (level_air < 0.0f) level_air = 0.0f;
            if (level_air > TANK_HEIGHT_CM) level_air = TANK_HEIGHT_CM;

            payload.water_level_cm = level_air;
            Serial.printf("[SENSOR US] JSN-SR04T: [ECHO_OK] Jarak: %u cm | Level Air: %.1f / %.1f cm\n",
                          dist, level_air, TANK_HEIGHT_CM);
        }

        // -------------------------------------------------------------
        // B. PENGUKURAN SENSOR GAS MQ-137 (AMONIA / NH3 — Rumus Branch Amel)
        // -------------------------------------------------------------
        float v_pin_137_mv = 0.0f;
        float v_ao_137_mv = 0.0f;
        SensorCircuitStatus status_137 = CIRCUIT_UNCONFIRMED;
        const bool  use_div_137 = (MQ_USE_VOLTAGE_DIVIDER != 0);
        const char* mode_137    = use_div_137 ? (g_div_valid_137 ? "DIV-NVS" : "DIV-FB") : "DIRECT-AO";
        float rtop_137  = g_div_valid_137 ? g_r_top_137    : MQ_FALLBACK_R_TOP_OHM;
        float rbot_137  = g_div_valid_137 ? g_r_bottom_137 : MQ_FALLBACK_R_BOTTOM_OHM;
        float k137_use  = g_div_valid_137 ? g_k_137        : MQ_FALLBACK_DIV_K;
        float rl137_use = g_rl_valid_137  ? g_rl_137       : MQ_FALLBACK_RL_OHM;
        float r0137_use = (g_r0_valid_137 && g_r0_137 > 0.0f) ? g_r0_137 : MQ137_FALLBACK_R0_OHM;

        float rs_137 = sampleAndCalculateRs(PIN_MQ137_AO, use_div_137, rtop_137, rbot_137, k137_use,
                                            true, rl137_use, &v_pin_137_mv, &v_ao_137_mv, &status_137);

        if (status_137 == CIRCUIT_OK && rs_137 > 0.0f) {
            float ratio_137 = rs_137 / r0137_use;
            // Rumus regresi kurva datasheet MQ-137 (branch Amel): PPM = 42.69 * (Rs/R0)^(-2.71)
            float ppm_137 = MQ137_PPM_A * powf(ratio_137, MQ137_PPM_B);
            if (!isfinite(ppm_137) || ppm_137 < 0.0f) ppm_137 = 0.0f;
            if (ppm_137 > 1000.0f) ppm_137 = 1000.0f;
            payload.ammonia_ppm = ppm_137;
            Serial.printf("[SENSOR GAS] MQ-137 [%s]: V_AO=%.0f mV | Rs=%.0f Ohm | Rs/R0=%.2f | NH3=%.2f ppm\n",
                          mode_137, v_ao_137_mv, rs_137, ratio_137, payload.ammonia_ppm);
        } else {
            payload.ammonia_ppm = 0.0f;
            Serial.printf("[SENSOR GAS] MQ-137 [%s]: V_pin=%.0f mV | Sinyal rendah/pemanasan | NH3=0.00 ppm\n",
                          mode_137, v_pin_137_mv);
        }

        // -------------------------------------------------------------
        // C. PENGUKURAN SENSOR GAS MQ-136 (HIDROGEN SULFIDA / H2S — Rumus Branch Amel)
        // -------------------------------------------------------------
        float v_pin_136_mv = 0.0f;
        float v_ao_136_mv = 0.0f;
        SensorCircuitStatus status_136 = CIRCUIT_UNCONFIRMED;
        const bool  use_div_136 = (MQ_USE_VOLTAGE_DIVIDER != 0);
        const char* mode_136    = use_div_136 ? (g_div_valid_136 ? "DIV-NVS" : "DIV-FB") : "DIRECT-AO";
        float rtop_136  = g_div_valid_136 ? g_r_top_136    : MQ_FALLBACK_R_TOP_OHM;
        float rbot_136  = g_div_valid_136 ? g_r_bottom_136 : MQ_FALLBACK_R_BOTTOM_OHM;
        float k136_use  = g_div_valid_136 ? g_k_136        : MQ_FALLBACK_DIV_K;
        float rl136_use = g_rl_valid_136  ? g_rl_136       : MQ_FALLBACK_RL_OHM;
        float r0136_use = (g_r0_valid_136 && g_r0_136 > 0.0f) ? g_r0_136 : MQ136_FALLBACK_R0_OHM;

        float rs_136 = sampleAndCalculateRs(PIN_MQ136_AO, use_div_136, rtop_136, rbot_136, k136_use,
                                            true, rl136_use, &v_pin_136_mv, &v_ao_136_mv, &status_136);

        if (status_136 == CIRCUIT_OK && rs_136 > 0.0f) {
            float ratio_136 = rs_136 / r0136_use;
            // Rumus regresi kurva datasheet MQ-136 (branch Amel): PPM = 36.98 * (Rs/R0)^(-3.08)
            float ppm_136 = MQ136_PPM_A * powf(ratio_136, MQ136_PPM_B);
            if (!isfinite(ppm_136) || ppm_136 < 0.0f) ppm_136 = 0.0f;
            if (ppm_136 > 500.0f) ppm_136 = 500.0f;
            payload.h2s_ppm = ppm_136;
            Serial.printf("[SENSOR GAS] MQ-136 [%s]: V_AO=%.0f mV | Rs=%.0f Ohm | Rs/R0=%.2f | H2S=%.2f ppm\n",
                          mode_136, v_ao_136_mv, rs_136, ratio_136, payload.h2s_ppm);
        } else {
            payload.h2s_ppm = 0.0f;
            Serial.printf("[SENSOR GAS] MQ-136 [%s]: V_pin=%.0f mV | Sinyal rendah/pemanasan | H2S=0.00 ppm\n",
                          mode_136, v_pin_136_mv);
        }

        // -------------------------------------------------------------
        // D. TEGANGAN BATERAI (DIPANTAU VIA DISPLAY LCD SCC — GPIO34 NONAKTIF)
        // -------------------------------------------------------------
        payload.battery_voltage = -1.0f;
        Serial.println(F("[BATERAI] Monitoring tegangan via display LCD SCC (GPIO34 tidak digunakan; sentinel -1.0V)"));

        // -------------------------------------------------------------
        // E. DETEKSI TOMBOL DARURAT SOS (GPIO 27)
        // -------------------------------------------------------------
        if (sos_triggered_immediate || digitalRead(PIN_BTN_SOS) == LOW) {
            payload.sos_triggered = 1;
            if (!sos_triggered_immediate) {
                Serial.println(F("[EMERGENCY SOS] Tombol SOS ditekan! Mengirim perintah buka kunci otomatis ke servo..."));
                enqueueActuatorCommand(CMD_UNLOCK_DOOR, SERVO_ANGLE_UNLOCKED);
            }
            sos_triggered_immediate = false;
        } else {
            payload.sos_triggered = 0;
        }

        // -------------------------------------------------------------
        // F. KIRIM DATA KE ANTREAN TRANSMISI LORA (Drop-Oldest jika penuh)
        // -------------------------------------------------------------
        if (xQueueSensorData != NULL) {
            if (xQueueSend(xQueueSensorData, &payload, pdMS_TO_TICKS(100)) != pdTRUE) {
                TelemetryPayload dropped;
                xQueueReceive(xQueueSensorData, &dropped, 0);
                xQueueSend(xQueueSensorData, &payload, 0);
                Serial.println(F("[PERINGATAN] Antrean telemetri penuh — paket lama diganti paket terbaru."));
            }
        }

        UBaseType_t stackRem = uxTaskGetStackHighWaterMark(NULL);
        Serial.printf("[RTOS] TaskSensors selesai sampling. Sisa Stack: %u Bytes\n", (unsigned int)stackRem);
        Serial.println(F("------------------------------------------------------------------------"));

        // Interval sampling telemetri 5 detik agar Dashboard & Downlink Servo responsif,
        // sementara tombol darurat SOS tetap dicek setiap 100 ms.
        for (int step = 0; step < 50; step++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (digitalRead(PIN_BTN_SOS) == LOW) {
                Serial.println(F("[EMERGENCY SOS] Tombol SOS ditekan! Membuka kunci servo & kirim paket darurat segera..."));
                enqueueActuatorCommand(CMD_UNLOCK_DOOR, SERVO_ANGLE_UNLOCKED);
                sos_triggered_immediate = true;
                break; // Langsung kirim telemetri SOS tanpa menunggu 5 detik
            }
        }
    }
}

// =========================================================================================
// 6. TASK 2: PENGENDALI AKTUATOR SERVO (CORE 0, PRIORITAS 2)
// =========================================================================================
void vTaskActuator(void *pvParameters) {
    (void)pvParameters;

    // 1. Inisialisasi awal MG90S 360° pada boot: pastikan diam di STOP (asumsi posisi fisik awal TERBUKA)
    Serial.println(F("[ACTUATOR INIT] Inisialisasi Mini Servo MG90S 360° pada GPIO 26 (posisi awal: TERBUKA)..."));
    g_door_locked = false;
    g_servo_actuator.setPeriodHertz(50);
    g_servo_actuator.attach(PIN_SERVO, 500, 2500);
    g_servo_actuator.writeMicroseconds(MG90S_PWM_STOP_US);
    vTaskDelay(pdMS_TO_TICKS(100));
    g_servo_actuator.detach();
    Serial.println(F("[ACTUATOR INIT] MG90S siap siaga menerima perintah Kiri (Buka) / Kanan (Kunci)."));

    for (;;) {
        ActuatorCommand cmd;
        if (xQueueReceive(xQueueActuatorCmd, &cmd, portMAX_DELAY) == pdTRUE) {
            if (strncmp(cmd.node_code, NODE_CODE, sizeof(cmd.node_code)) != 0 &&
                strncmp(cmd.node_code, "ALL", 3) != 0) {
                Serial.printf("[ACTUATOR WARN] Perintah diabaikan (Target node: %.8s != %.8s)\n",
                              cmd.node_code, NODE_CODE);
                continue;
            }

            Serial.printf("[ACTUATOR CMD] Diterima perintah ID: %u | Parameter: %u\n",
                          cmd.command_id, cmd.parameter);

            switch (cmd.command_id) {
                case CMD_LOCK_DOOR:
                    Serial.println(F("[ACTUATOR] Menjalankan perintah: KUNCI PINTU (Putar Kanan MG90S)"));
                    lockDoorMG90S();
                    break;

                case CMD_UNLOCK_DOOR:
                    Serial.println(F("[ACTUATOR] Menjalankan perintah: BUKA KUNCI (Putar Kiri MG90S)"));
                    unlockDoorMG90S();
                    break;

                case CMD_FLUSH:
                    Serial.println(F("[ACTUATOR] Menjalankan siklus Kunci -> Tahan 2.5s -> Buka"));
                    lockDoorMG90S();
                    vTaskDelay(pdMS_TO_TICKS(2500));
                    unlockDoorMG90S();
                    break;

                case CMD_DIRECT_ANGLE: {
                    // Slider manual dari Dashboard: >= 90 putar kanan (geser), < 90 putar kiri (geser)
                    if (cmd.parameter >= 90) {
                        uint16_t dur = (uint16_t)constrain((int)MG90S_TURN_90_MS * (cmd.parameter - 90 + 30) / 90, 50, 260);
                        spinServo360(MG90S_PWM_RIGHT_US, dur, "GESER KANAN MANUAL");
                        g_door_locked = true;
                    } else {
                        uint16_t dur = (uint16_t)constrain((int)MG90S_TURN_90_MS * (90 - cmd.parameter + 30) / 90, 50, 260);
                        spinServo360(MG90S_PWM_LEFT_US, dur, "GESER KIRI MANUAL");
                        g_door_locked = false;
                    }
                    break;
                }

                default:
                    Serial.printf("[ACTUATOR ERROR] Command ID %u tidak dikenal!\n", cmd.command_id);
                    break;
            }

            UBaseType_t stackRem = uxTaskGetStackHighWaterMark(NULL);
            Serial.printf("[RTOS] TaskActuator sisa stack: %u Bytes\n", (unsigned int)stackRem);
        }
    }
}

// =========================================================================================
// 7. TASK 3: TRANSMISI RADIO LORA SX1278 & JENDELA DENGAR DOWNLINK (CORE 1, PRIORITAS 3)
// =========================================================================================
static uint8_t readSX1278Register(uint8_t address);
static void writeSX1278Register(uint8_t address, uint8_t value);

static bool resetAndReinitLoRa() {
    pinMode(PIN_LORA_RESET, OUTPUT);
    digitalWrite(PIN_LORA_RESET, LOW);
    vTaskDelay(pdMS_TO_TICKS(20));
    digitalWrite(PIN_LORA_RESET, HIGH);
    vTaskDelay(pdMS_TO_TICKS(100));

    int st = radio.begin(LORA_FREQ, LORA_BW, LORA_SF, LORA_CR, LORA_SYNC_WORD, LORA_TX_POWER);
    if (st == RADIOLIB_ERR_NONE) {
        radio.setCRC(true);
        Serial.println(F("[LORA RECOVERY OK] SX1278 berhasil direset & diinisialisasi ulang."));
        return true;
    }
    Serial.printf("[LORA RECOVERY GAGAL] Kode RadioLib: %d\n", st);
    return false;
}

void vTaskLoRaTx(void *pvParameters) {
    (void)pvParameters;
    TelemetryPayload txData;
    uint8_t consecutiveTxFail = 0;

    Serial.println(F("[LORA TASK] vTaskLoRaTx aktif (Register IRQ Polling — kebal masalah DIO0/GPIO2)."));

    for (;;) {
        // Blokir sampai paket telemetri baru tersedia di antrean
        if (xQueueReceive(xQueueSensorData, &txData, portMAX_DELAY) == pdTRUE) {
            float estimatedToA = radio.getTimeOnAir(sizeof(TelemetryPayload)) / 1000.0f;

            Serial.println(F("\n========================================================================"));
            Serial.printf("[LORA TX] Mengirim Paket #%u ke Gateway Posko (Ukuran: %u Bytes)\n",
                          txData.sequence_no, (unsigned int)sizeof(TelemetryPayload));
            Serial.printf("  Node: %.8s | Uptime: %u s | Level Air: %.1f cm | NH3: %.2f | H2S: %.2f | Batt: %.2f V | SOS: %u\n",
                          txData.node_code, txData.uptime_seconds, txData.water_level_cm,
                          txData.ammonia_ppm, txData.h2s_ppm, txData.battery_voltage, txData.sos_triggered);
            Serial.printf("  Estimasi Time-on-Air (ToA): %.2f ms | Frek: %.3f MHz | SF%d | BW: %.1f kHz\n",
                          estimatedToA, LORA_FREQ, LORA_SF, LORA_BW);

            // Mulai transmisi RF nyata dan tunggu flag TxDone (bit 3 = 0x08) langsung dari RegIrqFlags (0x12).
            // Jika startTransmit() gagal (misal state register sisa RX window), langsung reset SX1278 dan
            // ulangi TX pada paket YANG SAMA (tidak perlu menunggu 2 siklus gagal / 30 detik!).
            unsigned long startTxTime = millis();
            int state = RADIOLIB_ERR_UNKNOWN;
            bool txDone = false;

            for (uint8_t txTry = 0; txTry < 2; txTry++) {
                writeSX1278Register(0x12, 0xFF); // Bersihkan seluruh IRQ flags SX1278
                startTxTime = millis();
                state = radio.startTransmit((uint8_t*)&txData, sizeof(TelemetryPayload));

                if (state == RADIOLIB_ERR_NONE) {
                    while ((millis() - startTxTime) < 1200UL) {
                        uint8_t irq = readSX1278Register(0x12);
                        if (irq & 0x08) { // TxDone flag pada SX1278 LoRa RegIrqFlags
                            txDone = true;
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(5));
                    }
                    radio.finishTransmit();
                    if (txDone) {
                        break; // TX sukses tuntas!
                    }
                    state = RADIOLIB_ERR_TX_TIMEOUT;
                }

                // Percobaan pertama gagal -> pulihkan SX1278 seketika dan ulangi pada paket ini juga
                if (txTry == 0) {
                    Serial.printf(">>> [TX RETRY] Percobaan 1 gagal (kode %d), mereset SX1278 & mengirim ulang Paket #%u...\n",
                                  state, txData.sequence_no);
                    resetAndReinitLoRa();
                }
            }
            unsigned long durationMs = millis() - startTxTime;

            if (state == RADIOLIB_ERR_NONE && txDone) {
                consecutiveTxFail = 0;
                Serial.printf(">>> [TX SUKSES] Paket #%u terkirim via RF nyata! Durasi: %lu ms (ToA ~%.0f ms)\n",
                              txData.sequence_no, durationMs, estimatedToA);
            } else {
                consecutiveTxFail++;
                Serial.printf(">>> [TX GAGAL] Kode kesalahan RadioLib: %d | Durasi: %lu ms (gagal beruntun: %u)\n",
                              state, durationMs, consecutiveTxFail);
            }

            // -------------------------------------------------------------
            // JENDELA DENGAR DOWNLINK (Polling RegIrqFlags 0x12 — 600 ms Window)
            // Gateway memancarkan downlink 145 ms setelah menerima uplink.
            // -------------------------------------------------------------
            vTaskDelay(pdMS_TO_TICKS(80));

            Serial.println(F("[LORA DOWNLINK] Membuka jendela dengar perintah (600 ms RX Window)..."));
            writeSX1278Register(0x12, 0xFF); // Bersihkan flag IRQ sebelum RX
            int rxStartState = radio.startReceive();
            bool rxDone = false;

            if (rxStartState == RADIOLIB_ERR_NONE) {
                unsigned long startRxTime = millis();
                while ((millis() - startRxTime) < 600UL) {
                    uint8_t irq = readSX1278Register(0x12);
                    if (irq & 0x40) { // RxDone flag pada SX1278 LoRa RegIrqFlags
                        rxDone = true;
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(5));
                }
            }

            if (rxDone) {
                uint8_t rxBuffer[sizeof(ActuatorCommand) + 2] = {0};
                int rxState = radio.readData(rxBuffer, sizeof(ActuatorCommand));
                if (rxState == RADIOLIB_ERR_NONE) {
                    size_t rxLen = radio.getPacketLength();
                    if (rxLen == sizeof(ActuatorCommand)) {
                        ActuatorCommand* rxCmd = (ActuatorCommand*)rxBuffer;
                        Serial.printf("[LORA DOWNLINK OK] Perintah diterima! Target: %.8s | CMD: %u | Param: %u | RSSI: %.1f dBm | SNR: %.1f dB\n",
                                      rxCmd->node_code, rxCmd->command_id, rxCmd->parameter,
                                      radio.getRSSI(), radio.getSNR());

                        if (xQueueActuatorCmd != NULL) {
                            if (xQueueSend(xQueueActuatorCmd, rxCmd, pdMS_TO_TICKS(100)) == pdTRUE) {
                                Serial.println(F("[LORA DOWNLINK OK] Perintah berhasil diteruskan ke TaskActuator."));
                            } else {
                                Serial.println(F("[LORA DOWNLINK WARN] Antrean TaskActuator penuh! Perintah di-drop."));
                            }
                        }
                    } else {
                        Serial.printf("[LORA DOWNLINK] Ukuran paket tidak cocok (%u bytes != %u bytes). Diabaikan.\n",
                                      (unsigned int)rxLen, (unsigned int)sizeof(ActuatorCommand));
                    }
                } else {
                    Serial.printf("[LORA DOWNLINK] Gagal baca data/CRC (Kode: %d)\n", rxState);
                }
            } else {
                Serial.println(F("[LORA DOWNLINK] Tidak ada perintah downlink (Timeout normal)."));
            }

            writeSX1278Register(0x12, 0xFF);
            radio.standby(); // Kembali ke standby mode hemat daya
            Serial.println(F("========================================================================\n"));
        }
    }
}

// =========================================================================================
// 8. DIAGNOSTIK SPI PROBE LANGSUNG SX1278 & SETUP SISTEM UTAMA
// =========================================================================================
static uint8_t readSX1278Register(uint8_t address) {
    SPI.beginTransaction(SPISettings(LORA_SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_LORA_NSS, LOW);
    SPI.transfer(address & 0x7F); // MSB = 0: operasi baca register
    uint8_t value = SPI.transfer(0x00);
    digitalWrite(PIN_LORA_NSS, HIGH);
    SPI.endTransaction();
    return value;
}

static void writeSX1278Register(uint8_t address, uint8_t value) {
    SPI.beginTransaction(SPISettings(LORA_SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_LORA_NSS, LOW);
    SPI.transfer(address | 0x80); // MSB = 1: operasi tulis register
    SPI.transfer(value);
    digitalWrite(PIN_LORA_NSS, HIGH);
    SPI.endTransaction();
}

static bool probeSX1278() {
    for (uint8_t attempt = 1; attempt <= 3; attempt++) {
        uint8_t version = readSX1278Register(0x42);
        Serial.printf("   [LORA SPI PROBE] Attempt %u/3 | RegVersion=0x%02X\n", attempt, version);
        if (version == 0x12) {
            uint8_t opBefore = readSX1278Register(0x01);
            // Urutan resmi SX1278: FSK Sleep (0x00) -> LoRa Sleep (0x80) -> LoRa Standby (0x81)
            writeSX1278Register(0x01, 0x00);
            delay(5);
            writeSX1278Register(0x01, 0x80);
            delay(5);
            uint8_t opSleep = readSX1278Register(0x01);
            writeSX1278Register(0x01, 0x81);
            delay(5);
            uint8_t opStandby = readSX1278Register(0x01);
            Serial.printf("   [LORA SPI WRITE TEST] RegOpMode: awal=0x%02X | LoRaSleep=0x%02X | LoRaStandby=0x%02X\n",
                          opBefore, opSleep, opStandby);
            return true;
        }
        delay(20);
    }
    Serial.println(F("   [LORA SPI PROBE] GAGAL: RegVersion bukan 0x12 (0x00=daya/SCK/MISO/RST, 0xFF=MISO/NSS lepas)."));
    return false;
}

void setup() {
    Serial.begin(115200);
    delay(1000); // Waktu stabilisasi Serial UART pada boot

    Serial.println();
    Serial.println(F("========================================================================"));
    Serial.println(F(" Smart-Sanitation eSOS — Node WC Firmware Integrasi [v2.1]              "));
    Serial.println(F(" Subsystem: MQ-137, MQ-136, JSN-SR04T, Servo MG90S 360, & LoRa SX1278    "));
    Serial.println(F(" Framework: Arduino-ESP32 v2.0.17 / Native Espressif FreeRTOS           "));
    Serial.println(F("========================================================================"));

    // 1. Inisialisasi Pin Tombol Darurat SOS
    pinMode(PIN_BTN_SOS, INPUT_PULLUP);

    // 2. Inisialisasi Antrean FreeRTOS
    xQueueSensorData  = xQueueCreate(4, sizeof(TelemetryPayload));
    xQueueActuatorCmd = xQueueCreate(4, sizeof(ActuatorCommand));

    if (xQueueSensorData == NULL || xQueueActuatorCmd == NULL) {
        Serial.println(F("[FATAL] Gagal membuat antrean FreeRTOS! Halting."));
        while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    // 3. Pre-inisialisasi NSS ke HIGH agar SX1278 tidak merespons noise boot ESP32
    pinMode(PIN_LORA_NSS, OUTPUT);
    digitalWrite(PIN_LORA_NSS, HIGH);
    delay(10);

    // 4. Hardware Reset SX1278 (LOW 20 ms, Settling time 100 ms)
    Serial.print(F("1. Melakukan Hardware Reset SX1278 (RST:15)... "));
    pinMode(PIN_LORA_RESET, OUTPUT);
    digitalWrite(PIN_LORA_RESET, LOW);
    delay(20);
    digitalWrite(PIN_LORA_RESET, HIGH);
    delay(100);
    Serial.println(F("[OK]"));

    // 5. Inisialisasi Bus Hardware SPI Eksplisit (Non-default pins: SCK=21, MISO=19, MOSI=18)
    Serial.printf("2. Inisialisasi Hardware SPI (SCK:%d, MISO:%d, MOSI:%d, NSS:%d)... ",
                  PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_NSS);
    SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, -1);
    delay(50);
    Serial.println(F("[OK]"));

    // 5B. Probe Register 0x42 langsung via SPI lalu reset bersih sebelum RadioLib::begin()
    Serial.println(F("2B. Verifikasi SPI Probe RegVersion (0x42)..."));
    probeSX1278();
    digitalWrite(PIN_LORA_RESET, LOW);
    delay(20);
    digitalWrite(PIN_LORA_RESET, HIGH);
    delay(50);

    // 6. Inisialisasi Register Radio SX1278 dengan Retry Loop
    Serial.print(F("3. Menghubungi Register Chip Semtech SX1278... "));
    int initState = RADIOLIB_ERR_UNKNOWN;
    for (int attempt = 1; attempt <= 3; attempt++) {
        initState = radio.begin(LORA_FREQ, LORA_BW, LORA_SF, LORA_CR, LORA_SYNC_WORD, LORA_TX_POWER);
        if (initState == RADIOLIB_ERR_NONE) break;
        digitalWrite(PIN_LORA_RESET, LOW);
        delay(20);
        digitalWrite(PIN_LORA_RESET, HIGH);
        delay(100);
    }

    if (initState == RADIOLIB_ERR_NONE) {
        Serial.println(F("[OK]"));
        radio.setCRC(true);
        Serial.println(F("   -> Radio SX1278 berhasil diinisialisasi (433.175 MHz)."));
    } else {
        Serial.printf("[GAGAL] Kode kesalahan: %d\n", initState);
        Serial.println(F("   -> Periksa kabel SPI dan jumper daya 3.3V ke SX1278."));
        while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    // 7. Pembuatan Task FreeRTOS dengan Verifikasi Alokasi Core & Prioritas
    Serial.println(F("4. Meluncurkan Task FreeRTOS..."));

    BaseType_t retSensors = xTaskCreatePinnedToCore(
        vTaskSensors,
        "TaskSensors",
        4096,
        NULL,
        1,
        &xHandleTaskSensors,
        0 // Core 0 (PRO_CPU)
    );

    BaseType_t retActuator = xTaskCreatePinnedToCore(
        vTaskActuator,
        "TaskActuator",
        4096,
        NULL,
        2,
        &xHandleTaskActuator,
        0 // Core 0 (PRO_CPU)
    );

    BaseType_t retLoRa = xTaskCreatePinnedToCore(
        vTaskLoRaTx,
        "TaskLoRaTx",
        6144,
        NULL,
        3,
        &xHandleTaskLoRaTx,
        1 // Core 1 (APP_CPU)
    );

    if (retSensors == pdPASS && retActuator == pdPASS && retLoRa == pdPASS) {
        Serial.println(F("[BOOT] Seluruh Task FreeRTOS berhasil diluncurkan!"));
        Serial.println(F("  - TaskSensors : Core 0, Prioritas 1 (MQ-137, MQ-136, JSN-SR04T, SOS)"));
        Serial.println(F("  - TaskActuator: Core 0, Prioritas 2 (Mini Servo MG90S 360° pada GPIO 26)"));
        Serial.println(F("  - TaskLoRaTx  : Core 1, Prioritas 3 (Transmisi LoRa & Jendela Downlink)"));
    } else {
        Serial.println(F("[FATAL] Gagal membuat Task FreeRTOS! Halting."));
        while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    Serial.println(F("========================================================================\n"));
}

// =========================================================================================
// 9. ARDUINO LOOP (PENGHAPUSAN TASK LOOP UNTUK REKLAMASI MEMORI)
// =========================================================================================
void loop() {
    // Menghapus loopTask pada Core 1 agar memori 8KB stack direklamasi oleh Idle Task
    vTaskDelete(NULL);
}

#endif // IS_NODE_WC
