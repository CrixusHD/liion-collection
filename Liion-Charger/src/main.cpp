#include <Arduino.h>
#include <Wire.h>
#include <EEPROM.h>
#include <avr/wdt.h>
#include <string.h>

/*
 * ===================== I2C-Protokoll (ATtiny3216 = Slave) =====================
 * Schreiben (Master -> Slave), erstes Byte = Befehl (gleiche Nummern wie beim Discharger):
 *   0x03 <adresse 0x08..0x77> I2C-Adresse setzen (EEPROM, wirkt sofort)
 *   0x10                      Lesemodus: Datenstruct (18 Byte)  [Standard]
 *   0x12                      Lesemodus: aktuelle I2C-Adresse (1 Byte)
 *
 * Datenstruct (little endian):
 *   uint16 voltage[8]         Akkuspannung in mV, Index 0 = Akku 1 (0 = kein Akku)
 *   uint16 vdd_mv             Versorgungsspannung des ATtiny in mV
 *
 * Die Werte werden einmal pro Sekunde neu gemessen.
 */

namespace {

constexpr uint8_t kChannels = 8;
constexpr uint32_t kMeasureMs = 1000;
constexpr uint8_t kSamples = 64;           // Oversampling pro Messung

constexpr uint8_t kDefaultAddress = 0x50;

// Der ADC misst gegen VDD. Die 5 V der Lader schwanken unter Last, daher wird VDD
// ueber die interne Referenz bestimmt. Abgleich: kIntRefMv * (VDD Multimeter / vdd_mv).
constexpr uint32_t kIntRefMv = 1100;
constexpr uint32_t kAdcMax = 1023UL;

// Spannungsteiler pro Kanal: 200 Ohm nach oben, nach unten 10 k (ADC) parallel
// 10 k (Gate-Widerstand, Gate liegt im Betrieb ueber den N-FET auf GND) = 5 k
constexpr uint32_t kDividerNum = 5200UL;
constexpr uint32_t kDividerDen = 5000UL;

enum Command : uint8_t {
    CMD_SET_ADDRESS = 0x03,
    CMD_READ_DATA = 0x10,
    CMD_READ_ADDRESS = 0x12
};

struct __attribute__((packed)) I2cData {
    uint16_t voltage[kChannels];  // mV
    uint16_t vdd_mv;
};
static_assert(sizeof(I2cData) == 18, "I2cData muss exakt 18 Byte gross sein");
static_assert(sizeof(I2cData) <= BUFFER_LENGTH, "I2cData muss in den Wire-Puffer passen");

struct __attribute__((packed)) Settings {
    uint8_t magic;
    uint8_t address;
};
constexpr uint8_t kSettingsMagic = 0xA5;


// Reihenfolge auf der Platine: Akku 1 = ganz rechts
constexpr uint8_t kSensePins[kChannels] = {
        PIN_PB5, PIN_PB4, PIN_PB1, PIN_PB0, PIN_PC0, PIN_PC1, PIN_PC2, PIN_PC3
};

// Von ISR und Hauptschleife gemeinsam genutzt
volatile uint8_t i2cAddress = kDefaultAddress;
volatile bool addressChanged = false;
volatile bool settingsDirty = false;
volatile uint8_t readMode = CMD_READ_DATA;
I2cData snapshot;  // Zugriff in loop() nur mit gesperrten Interrupts

uint32_t lastMeasure = 0;


uint16_t readVddMv() {
    analogRead(ADC_INTREF);  // erstes Sample nach Kanalwechsel verwerfen
    uint32_t sum = 0;
    for (uint8_t i = 0; i < kSamples; i++) {
        sum += static_cast<uint16_t>(analogRead(ADC_INTREF));
    }
    if (sum == 0) return 0;
    return static_cast<uint16_t>(kIntRefMv * kAdcMax * kSamples / sum);
}

// Mittelwert ueber mehrere ADC-Samples, zurueckgerechnet auf die Akkuspannung in mV
uint16_t readMilliVolt(uint8_t pin, uint16_t vddMv) {
    const bool onAdc1 = digitalPinToPort(pin) == PC;  // PC0..PC3 nur an ADC1 verfuegbar
    uint32_t sum = 0;
    for (uint8_t i = 0; i < kSamples; i++) {
        sum += static_cast<uint16_t>(onAdc1 ? analogRead1(pin) : analogRead(pin));
    }
    const uint32_t div = kAdcMax * kSamples;
    const uint32_t pinMv = (sum * vddMv + div / 2) / div;
    return static_cast<uint16_t>(pinMv * kDividerNum / kDividerDen);
}

void measure() {
    I2cData d;
    d.vdd_mv = readVddMv();
    for (uint8_t i = 0; i < kChannels; i++) {
        d.voltage[i] = readMilliVolt(kSensePins[i], d.vdd_mv);
    }
    noInterrupts();
    memcpy(&snapshot, &d, sizeof(d));
    interrupts();
}

// ---------------------------------------------------------------- EEPROM
void loadSettings() {
    Settings s;
    EEPROM.get(0, s);
    if (s.magic == kSettingsMagic && s.address >= 0x08 && s.address <= 0x77) {
        i2cAddress = s.address;
    }
}

void saveSettings() {
    Settings s{kSettingsMagic, i2cAddress};
    EEPROM.put(0, s);  // put() schreibt nur geaenderte Bytes (schont das EEPROM)
}

// ---------------------------------------------------------------- I2C
void onReceiveHandler(int count) {
    if (count < 1) return;
    const uint8_t cmd = Wire.read();
    const int arg = Wire.available() ? Wire.read() : -1;
    while (Wire.available()) Wire.read();  // Rest verwerfen

    switch (cmd) {
        case CMD_SET_ADDRESS:
            if (arg >= 0x08 && arg <= 0x77) {
                i2cAddress = static_cast<uint8_t>(arg);
                addressChanged = true;
                settingsDirty = true;
            }
            break;
        case CMD_READ_DATA:
        case CMD_READ_ADDRESS:
            readMode = cmd;
            break;
        default:
            break;
    }
}

void onRequestHandler() {
    if (readMode == CMD_READ_ADDRESS) {
        Wire.write(static_cast<uint8_t>(i2cAddress));
    } else {
        Wire.write(reinterpret_cast<const uint8_t *>(&snapshot), sizeof(snapshot));
    }
}

void startI2cSlave() {
    Wire.end();  // sauberer Zustand, auch beim ersten Start
    Wire.begin(static_cast<uint8_t>(i2cAddress));
    // Interne Pull-ups nur als Rueckfall, der Bus braucht externe (z. B. 4,7 kOhm)
    pinConfigure(PIN_WIRE_SDA_PINSWAP_1, PIN_PULLUP_ON);
    pinConfigure(PIN_WIRE_SCL_PINSWAP_1, PIN_PULLUP_ON);
    Wire.onReceive(onReceiveHandler);
    Wire.onRequest(onRequestHandler);
}

}  // namespace

void setup() {
    // Watchdog (~2 s): haengt die Firmware, startet der ATtiny neu
    _PROTECTED_WRITE(WDT.CTRLA, WDT_PERIOD_2KCLK_gc);

    // SDA und SCL auf alternative Pins (PA1 / PA2), PB0/PB1 sind Messeingaenge
    Wire.swap(1);

    init_ADC0();
    init_ADC1();

    // Interne 1,1-V-Referenz fuer readVddMv(), der ADC selbst bleibt auf VDD
    VREF.CTRLA = (VREF.CTRLA & ~VREF_ADC0REFSEL_gm) | VREF_ADC0REFSEL_1V1_gc;
    VREF.CTRLB |= VREF_ADC0REFEN_bm;
    delay(1);

    for (const uint8_t pin: kSensePins) {
        // Digitalen Eingangspuffer am Analogpin abschalten (weniger Rauschen und Strom)
        pinConfigure(pin, PIN_DIR_INPUT | PIN_INPUT_DISABLE);
    }

    loadSettings();
    measure();
    lastMeasure = millis();
    startI2cSlave();
}

void loop() {
    wdt_reset();

    if (millis() - lastMeasure >= kMeasureMs) {
        lastMeasure += kMeasureMs;
        measure();
    }

    if (settingsDirty) {
        settingsDirty = false;
        saveSettings();
    }
    if (addressChanged) {
        addressChanged = false;
        startI2cSlave();
    }
}
