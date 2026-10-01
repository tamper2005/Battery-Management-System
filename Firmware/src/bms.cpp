#include <Arduino.h>
#include <stdint.h>
#include "bms.h"
#include "Linduino.h"
#include "LT_SPI.h"
#include "UserInterface.h"
#include "LTC681x.h"
#include "LTC6813.h"
#include <SPI.h>
#include <math.h>

#define ENABLED 1
#define DISABLED 0

const uint8_t TOTAL_IC = 1;  // Number of ICs in the daisy chain

// ADC Command Configurations
const uint8_t ADC_CONVERSION_MODE = MD_7KHZ_3KHZ;
const uint8_t ADC_DCP = DCP_DISABLED;
const uint8_t CELL_CH_TO_CONVERT = CELL_CH_ALL;
const uint8_t AUX_CH_TO_CONVERT = AUX_CH_ALL;  // Read all AUX channels (GPIO1-GPIO9)
const uint8_t NO_OF_REG = REG_ALL;

// Consistent GPIO mapping: GPIO n uses AUX index n-1
// All 9 GPIOs (GPIO1-GPIO9) are used as thermistor measurement inputs.

const uint8_t GPIO_COUNT = 9;
// ✅ TIMING CONSTANTS
const uint8_t GPIO_SETTLING_DELAY_MS = 5;
const uint8_t ADC_SETTLING_DELAY_MS = 3;

// Thermistor parameters (10k NTC)
const float REFERENCE_RESISTANCE = 10000.0;
const float NOMINAL_RESISTANCE = 10000.0;
const float NOMINAL_TEMPERATURE = 25.0 + 273.15;
const float BETA_COEFFICIENT = 3950.0;

// Global Battery Variables
cell_asic bms_ic[TOTAL_IC];

// Safety tracking variables
bool temp_fault_detected = false;
unsigned long fault_start_time = 0;

// Function Prototypes
void print_cells(uint8_t datalog_en);
void check_error(int error);
void read_thermistor_temps(const char* label);
void complete_thermistor_cycle();
void check_temp_limits(float temperature, int thermistor_number);
void trigger_shutdown(float temperature, int thermistor_number);
void trigger_shutdown_error(const char* reason, int gpio_number);
void enter_shutdown_state();

float get_gpio_voltage(const cell_asic& ic, int gpio_number) {
    const int aux_index = gpio_number - 1;
    const int aux_count = (int)(sizeof(ic.aux.a_codes) / sizeof(ic.aux.a_codes[0]));
    if (aux_index < 0 || aux_index >= aux_count) {
        return NAN;
    }
    return ic.aux.a_codes[aux_index] * 0.0001;
}

void bms_init() {
    // Initialize SPI CS pin for LTC6813
    pinMode(CS_PIN, OUTPUT);
    digitalWrite(CS_PIN, HIGH);  // CS idle high

    // Initialize SPI - use Teensy-compatible API
    SPI.begin();
    SPI.setDataMode(SPI_MODE3);           // LTC6813 uses CPOL=1, CPHA=1
    SPI.setBitOrder(MSBFIRST);
    SPI.setClockDivider(SPI_CLOCK_DIV64); // ~250kHz safe for LTC6813

    LTC6813_init_cfg(TOTAL_IC, bms_ic);
    LTC6813_init_cfgb(TOTAL_IC, bms_ic);

    bool gpioBits_a[5] = {true, true, true, true, true};  // GPIO1-GPIO5 all as measurement inputs
    bool dccBits_a[12] = {false, false, false, false, false, false, false, false, false, false, false, false};
    bool dctoBits[4] = {true, false, true, false};
    bool psBits[2] = {false, false};
    bool gpioBits_b[4] = {true, true, true, true};  // GPIO6-GPIO9 all as measurement inputs
    bool dccBits_b[7] = {false, false, false, false, false, false, false};

    for (uint8_t current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        LTC6813_set_cfgr(current_ic, bms_ic, true, false, gpioBits_a, dccBits_a, dctoBits, 30000, 41000);
        LTC6813_set_cfgrb(current_ic, bms_ic, false, true, psBits, gpioBits_b, dccBits_b);
    }

    LTC6813_reset_crc_count(TOTAL_IC, bms_ic);
    LTC6813_init_reg_limits(TOTAL_IC, bms_ic);

    // Wake up the LTC6813 - multiple attempts to ensure reliable wake from deep sleep
    for (int i = 0; i < 3; i++) {
        wakeup_sleep(TOTAL_IC);
        delay(10);
    }

    // Write config to hardware
    wakeup_idle(TOTAL_IC);
    LTC6813_wrcfg(TOTAL_IC, bms_ic);
    wakeup_idle(TOTAL_IC);
    LTC6813_wrcfgb(TOTAL_IC, bms_ic);

    // Verify SPI communication by reading back config
    delay(10);
    wakeup_idle(TOTAL_IC);
    int8_t error = LTC6813_rdcfg(TOTAL_IC, bms_ic);
    if (error == -1) {
        Serial.println("!!! SPI ERROR: Cannot communicate with LTC6813 !!!");
        Serial.println("Check wiring: MOSI=11, MISO=12, SCK=13, CS=10");
    } else {
        Serial.println("SPI communication verified OK");
    }
    
    delay(GPIO_SETTLING_DELAY_MS);
    
    Serial.println("=== LTC6813 Thermistor System Ready ===");
}

void bms_update() {
    int8_t error = 0;
    uint32_t conv_time = 0;

    // If a fault was latched on a previous cycle, stop here and stay shut down.
    if (temp_fault_detected) {
        enter_shutdown_state();
        return;
    }

    // Always read cell voltages first
    wakeup_sleep(TOTAL_IC);
    wakeup_idle(TOTAL_IC);
    LTC6813_adcv(ADC_CONVERSION_MODE, ADC_DCP, CELL_CH_TO_CONVERT);
    conv_time = LTC6813_pollAdc();

    Serial.print(F("Cell conversion completed in: "));
    Serial.print(((float)conv_time / 1000), 1);
    Serial.println(F(" ms"));

    wakeup_idle(TOTAL_IC);
    error = LTC6813_rdcv(NO_OF_REG, TOTAL_IC, bms_ic);
    check_error(error);
    print_cells(0);

    // A PEC error above may have latched a fault - don't start a scan if so.
    if (temp_fault_detected) {
        enter_shutdown_state();
        return;
    }

    complete_thermistor_cycle();

    delay(30);
}

void bms_print_cells() {
    print_cells(0);
}

void print_cells(uint8_t datalog_en) {
    for (int current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        const int max_cell_count = (int)(sizeof(bms_ic[current_ic].cells.c_codes) / sizeof(bms_ic[current_ic].cells.c_codes[0]));
        int cell_count = (int)bms_ic[current_ic].ic_reg.cell_channels;
        if (cell_count < 0 || cell_count > max_cell_count) {
            cell_count = max_cell_count;
        }

        Serial.print("IC ");
        Serial.print(current_ic + 1);
        Serial.print(": ");
        
        for (int i = 0; i < cell_count; i++) {
            Serial.print("C");
            Serial.print(i + 1);
            Serial.print(": ");
            Serial.print(bms_ic[current_ic].cells.c_codes[i] * 0.0001, 4);
            Serial.print("V, ");
        }
        Serial.println();

        // Machine-parseable output for GUI
        Serial.print("DATA:CELL:");
        for (int i = 0; i < cell_count; i++) {
            if (i > 0) Serial.print(",");
            Serial.print(bms_ic[current_ic].cells.c_codes[i] * 0.0001, 4);
        }
        Serial.println();
    }
}

void complete_thermistor_cycle() {

    // All 9 GPIOs are measurement inputs now - a single pass reads every channel.
    read_thermistor_temps("All_GPIO");

    delay(15);

    Serial.println("========================================");
    Serial.println("    COMPLETE THERMISTOR CYCLE END");
    Serial.println("========================================\n");
}

void read_thermistor_temps(const char* label) {
    int8_t error = 0;

    bool gpio_array[5] = {true, true, true, true, true};  // GPIO1-GPIO5 as inputs
    bool gpioBits_b[4] = {true, true, true, true};        // GPIO6-GPIO9 as inputs

    for (uint8_t current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        LTC6813_set_cfgr_gpio(current_ic, bms_ic, gpio_array);
        LTC6813_set_cfgrb_gpio_b(current_ic, bms_ic, gpioBits_b);
    }

    wakeup_sleep(TOTAL_IC);
    wakeup_idle(TOTAL_IC);
    LTC6813_wrcfg(TOTAL_IC, bms_ic);
    wakeup_idle(TOTAL_IC);
    LTC6813_wrcfgb(TOTAL_IC, bms_ic);
    delay(ADC_SETTLING_DELAY_MS);
    
    wakeup_idle(TOTAL_IC);
    LTC6813_adax(ADC_CONVERSION_MODE, AUX_CH_TO_CONVERT);
    LTC6813_pollAdc();

    wakeup_idle(TOTAL_IC);
    error = LTC6813_rdaux(NO_OF_REG, TOTAL_IC, bms_ic);
    check_error(error);

    Serial.print("  📊 Thermistor Readings (");
    Serial.print(label);
    Serial.println("):");

    for (int current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        Serial.print("     IC "); Serial.print(current_ic + 1); Serial.print(": ");

        for (int gpio_number = 1; gpio_number <= GPIO_COUNT; gpio_number++) {
            const int thermistor_id = gpio_number;

            float voltage = get_gpio_voltage(bms_ic[current_ic], gpio_number);

            if (voltage <= 0.01 || voltage >= 4.99) {
                Serial.print("T");
                Serial.print(gpio_number);
                Serial.print(": ERROR, ");
                trigger_shutdown_error("Thermistor read error", thermistor_id);
                continue;
            }

            float thermistor_resistance = (REFERENCE_RESISTANCE * voltage) / (5.0 - voltage);
            float ln_ratio = log(thermistor_resistance / NOMINAL_RESISTANCE);
            float temp_kelvin = 1.0 / ((1.0 / NOMINAL_TEMPERATURE) + (ln_ratio / BETA_COEFFICIENT));
            float temperature_celsius = temp_kelvin - 273.15;

            Serial.print("T");
            Serial.print(gpio_number);
            Serial.print(":");
            Serial.print(temperature_celsius, 1);
            Serial.print("°C, ");

            // Check safety limits for every GPIO channel
            check_temp_limits(temperature_celsius, thermistor_id);
        }
        Serial.println();

        // Machine-parseable output for GUI
        Serial.print("DATA:TEMP:");
        bool first_temp = true;
        for (int gpio_number = 1; gpio_number <= GPIO_COUNT; gpio_number++) {
            const int thermistor_id = gpio_number;
            float voltage = get_gpio_voltage(bms_ic[current_ic], gpio_number);
            if (voltage <= 0.01 || voltage >= 4.99) continue;
            float thermistor_resistance = (REFERENCE_RESISTANCE * voltage) / (5.0 - voltage);
            float ln_ratio = log(thermistor_resistance / NOMINAL_RESISTANCE);
            float temp_kelvin2 = 1.0 / ((1.0 / NOMINAL_TEMPERATURE) + (ln_ratio / BETA_COEFFICIENT));
            float temp_c = temp_kelvin2 - 273.15;
            if (!first_temp) Serial.print(",");
            Serial.print(thermistor_id);
            Serial.print(":");
            Serial.print(temp_c, 1);
            first_temp = false;
        }
        Serial.println();
    }
}

void check_temp_limits(float temperature, int thermistor_number) {
    if (temperature < 10.0) {
        Serial.print("  ⚠ UNDERTEMP: T");
        Serial.print(thermistor_number);
        Serial.print(" = ");
        Serial.print(temperature, 1);
        Serial.println("°C");
        trigger_shutdown(temperature, thermistor_number);
    }
    else if (temperature > 45.0) {
        Serial.print("  ⚠ OVERTEMP: T");
        Serial.print(thermistor_number);
        Serial.print(" = ");
        Serial.print(temperature, 1);
        Serial.println("°C");
        trigger_shutdown(temperature, thermistor_number);
    }
}

void trigger_shutdown(float temperature, int thermistor_number) {
    if (!temp_fault_detected) {
        temp_fault_detected = true;
        fault_start_time = millis();
        Serial.println("\n!!! TEMPERATURE FAULT DETECTED !!!");
        Serial.print("Fault caused by T");
        Serial.print(thermistor_number);
        Serial.print(" at ");
        Serial.print(temperature, 1);
        Serial.println("°C");
        Serial.println("Initiating shutdown sequence...");
    }
}

void trigger_shutdown_error(const char* reason, int gpio_number) {
    if (!temp_fault_detected) {
        temp_fault_detected = true;
        fault_start_time = millis();
        Serial.println("\n!!! SYSTEM ERROR DETECTED !!!");
        Serial.print("Reason: ");
        Serial.println(reason);
        if (gpio_number > 0) {
            Serial.print("Source GPIO/T");
            Serial.println(gpio_number);
        }
        Serial.println("Initiating shutdown sequence...");
    }
}

void enter_shutdown_state() {
    static bool announced = false;
    if (!announced) {
        announced = true;
        unsigned long stop_time = millis();
        Serial.println("\n******** SYSTEM SHUTDOWN ********");
        Serial.print("Fault latched after ");
        Serial.print((stop_time - fault_start_time) / 1000.0, 3);
        Serial.println(" seconds of runtime");
        Serial.println("BMS halted - cell and thermistor scanning stopped");
    }

    // Keep the pack de-energized: hold CS idle and stop all ADC activity.
    digitalWrite(CS_PIN, HIGH);
}

void check_error(int error) {
    if (error == -1) {
        Serial.println(F("A PEC error was detected in the received data"));
        trigger_shutdown_error("PEC communication error", -1);
    }
}