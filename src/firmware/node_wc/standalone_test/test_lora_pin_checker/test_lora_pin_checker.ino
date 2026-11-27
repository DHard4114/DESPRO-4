/**
 * =========================================================================================
 * Smart-Sanitation eSOS — DIAGNOSTIK PIN & SOLDER LORA SX1278 (Node WC)
 * Fungsi:
 *   1. Menguji kondisi elektrikal (short GND / short VCC / floating) tiap pin ESP32.
 *   2. Melakukan live-loop baca RegVersion (0x42) dan tulis RegOpMode (0x01) + RegSyncWord (0x39)
 *      setiap 1 detik agar solderan dingin/kendor langsung ketahuan saat kaki ditekan/digoyang.
 * =========================================================================================
 */
#include <Arduino.h>
#include <SPI.h>

#define PIN_SCK   21
#define PIN_MISO  19
#define PIN_MOSI  18
#define PIN_NSS    5
#define PIN_RST   15
#define PIN_DIO0   2

struct PinInfo {
    const char* name;
    uint8_t gpio;
};

static const PinInfo LORA_PINS[] = {
    {"SCK ", PIN_SCK},
    {"MISO", PIN_MISO},
    {"MOSI", PIN_MOSI},
    {"NSS ", PIN_NSS},
    {"RST ", PIN_RST},
    {"DIO0", PIN_DIO0},
};

static uint8_t spiRead(uint8_t reg) {
    SPI.beginTransaction(SPISettings(250000, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_NSS, LOW);
    SPI.transfer(reg & 0x7F);
    uint8_t val = SPI.transfer(0x00);
    digitalWrite(PIN_NSS, HIGH);
    SPI.endTransaction();
    return val;
}

static void spiWrite(uint8_t reg, uint8_t val) {
    SPI.beginTransaction(SPISettings(250000, MSBFIRST, SPI_MODE0));
    digitalWrite(PIN_NSS, LOW);
    SPI.transfer(reg | 0x80);
    SPI.transfer(val);
    digitalWrite(PIN_NSS, HIGH);
    SPI.endTransaction();
}

static void checkPinStates() {
    Serial.println(F("\n--- [1] CEK STATE ELEKTRIKAL TIAP PIN (SHORT / FLOATING) ---"));
    for (const auto& p : LORA_PINS) {
        pinMode(p.gpio, INPUT_PULLUP);
        delay(5);
        int hi = digitalRead(p.gpio);

        pinMode(p.gpio, INPUT_PULLDOWN);
        delay(5);
        int lo = digitalRead(p.gpio);

        const char* status = "OK (Bebas / Normal)";
        if (hi == LOW && lo == LOW)       status = "PERINGATAN: TERTARIK KE GND (SHORT/TERHUBUNG GND)!";
        else if (hi == HIGH && lo == HIGH) status = "PERINGATAN: TERTARIK KE 3.3V (PULL-UP KUAT / SHORT VCC)!";

        Serial.printf("  %s (GPIO %2u) | PullUp=%d | PullDown=%d -> %s\n", p.name, p.gpio, hi, lo, status);
    }
    Serial.println(F("-------------------------------------------------------------\n"));
}

void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println(F("\n============================================================="));
    Serial.println(F("   DIAGNOSTIK PIN & SOLDER LORA RA-02 (SX1278) - LIVE MODE   "));
    Serial.println(F("============================================================="));

    // 1. Cek kondisi pin satu per satu sebelum SPI aktif
    checkPinStates();

    // 2. Reset SX1278 & aktifkan SPI 250 kHz
    pinMode(PIN_NSS, OUTPUT);
    digitalWrite(PIN_NSS, HIGH);
    pinMode(PIN_RST, OUTPUT);
    digitalWrite(PIN_RST, LOW);
    delay(20);
    digitalWrite(PIN_RST, HIGH);
    delay(100);
    pinMode(PIN_DIO0, INPUT);

    SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI, -1);
    delay(50);

    Serial.println(F("--- [2] LIVE LOOP BACA & TULIS REGISTER (TIAP 1 DETIK) ---"));
    Serial.println(F("Tips: Sambil berjalan, tekan/goyang pelan tiap kaki solderan Ra-02!"));
}

void loop() {
    static uint32_t iter = 0;
    iter++;

    uint8_t ver = spiRead(0x42);          // Harus 0x12
    spiWrite(0x01, 0x80);                 // Tulis LoRa Sleep
    delay(2);
    uint8_t opSleep = spiRead(0x01);      // Harus 0x80
    spiWrite(0x01, 0x81);                 // Tulis LoRa Standby
    delay(2);
    uint8_t opStdby = spiRead(0x01);      // Harus 0x81
    spiWrite(0x39, 0x12);                 // Tulis SyncWord 0x12
    delay(2);
    uint8_t syncW = spiRead(0x39);        // Harus 0x12
    int dio0 = digitalRead(PIN_DIO0);

    bool okRead  = (ver == 0x12);
    bool okWrite = (opSleep == 0x80 && opStdby == 0x81 && syncW == 0x12);

    Serial.printf("[#%03lu] Ver(0x42)=0x%02X | OpSleep=0x%02X | OpStdby=0x%02X | Sync=0x%02X | DIO0=%d => ",
                  (unsigned long)iter, ver, opSleep, opStdby, syncW, dio0);

    if (okRead && okWrite) {
        Serial.println(F("ALL PASS [SOLDERAN SEHAT!]"));
    } else if (okRead && !okWrite) {
        Serial.println(F("BACA OK, TULIS GAGAL [CEK SOLDER MOSI D18 / RST D15 / 3.3V!]"));
    } else if (ver == 0x00) {
        Serial.println(F("GAGAL 0x00 [CEK SOLDER 3.3V / GND / SCK D21 / MISO D19 / RST D15!]"));
    } else if (ver == 0xFF) {
        Serial.println(F("GAGAL 0xFF [CEK SOLDER MISO D19 / NSS D5!]"));
    } else {
        Serial.println(F("DATA KORUP [SOLDERAN KENDOR / NOISE SPI!]"));
    }

    delay(1000);
}
