#include <Arduino.h>
#include <stdint.h>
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
const uint8_t AUX_CH_TO_CONVERT = AUX_CH_ALL;  // GPIOs 1,2,6,7,8,9
const uint8_t NO_OF_REG = REG_ALL;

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
bool current_mux_state = false;  // Track current mux state

// Safety tracking variables
bool temp_fault_detected = false;
unsigned long fault_start_time = 0;

// Function Prototypes
void print_cells(uint8_t datalog_en);
void check_error(int error);
void read_thermistor_temps(const char* mux_label);
void set_mux_position(bool mux_select);
void complete_thermistor_cycle();
void check_temp_limits(float temperature, int thermistor_number);
void trigger_shutdown(float temperature, int thermistor_number);

void setup() {
    Serial.begin(115200);
    quikeval_SPI_connect();
    spi_enable(SPI_CLOCK_DIV64);

    LTC6813_init_cfg(TOTAL_IC, bms_ic);
    LTC6813_init_cfgb(TOTAL_IC, bms_ic);

    bool gpioBits_a[5] = {true, true, true, false, true};  // Initial GPIO config
    bool dccBits_a[12] = {true, true, true, true, true, true, false, false, false, false, false, false};
    bool dctoBits[4] = {true, false, true, false};
    bool psBits[2] = {false, false};
    bool gpioBits_b[4] = {true, true, true, true};  // GPIO 6,7,8,9 as inputs
    bool dccBits_b[7] = {false, false, false, false, false, false, false};

    for (uint8_t current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        LTC6813_set_cfgr(current_ic, bms_ic, true, false, gpioBits_a, dccBits_a, dctoBits, 30000, 41000);
        LTC6813_set_cfgrb(current_ic, bms_ic, false, true, psBits, gpioBits_b, dccBits_b);
    }

    LTC6813_reset_crc_count(TOTAL_IC, bms_ic);
    LTC6813_init_reg_limits(TOTAL_IC, bms_ic);
    wakeup_sleep(TOTAL_IC);
    
    delay(GPIO_SETTLING_DELAY_MS);
    
    Serial.println("=== LTC6813 Thermistor System Ready ===");
}

void loop() {
    // If fault was detected, stop executing loop
    if (temp_fault_detected) {
        unsigned long stop_time = millis();
        Serial.println("\n******** SYSTEM SHUTDOWN ********");
        Serial.print("maa chud gayi in: ");
        Serial.print((stop_time - fault_start_time) / 1000.0, 3);
        Serial.println(" seconds");
        while (1); // Halt execution
    }

    int8_t error = 0;
    uint32_t conv_time = 0;

    // Always read cell voltages first
    wakeup_sleep(TOTAL_IC);
    LTC6813_adcv(ADC_CONVERSION_MODE, ADC_DCP, CELL_CH_TO_CONVERT);
    wakeup_sleep(TOTAL_IC);
    conv_time = LTC6813_pollAdc();

    Serial.print(F("Cell conversion completed in: "));
    Serial.print(((float)conv_time / 1000), 1);
    Serial.println(F(" ms"));

    error = LTC6813_rdcv(NO_OF_REG, TOTAL_IC, bms_ic);
    check_error(error);
    print_cells(0);

    complete_thermistor_cycle();

    delay(30);
}

void print_cells(uint8_t datalog_en) {
    for (int current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        Serial.print("IC ");
        Serial.print(current_ic + 1);
        Serial.print(": ");
        
        for (int i = 0; i < bms_ic[0].ic_reg.cell_channels; i++) {
            Serial.print("C");
            Serial.print(i + 1);
            Serial.print(": ");
            Serial.print(bms_ic[current_ic].cells.c_codes[i] * 0.0001, 4);
            Serial.print("V, ");
        }
        Serial.println();
    }
}

void complete_thermistor_cycle() {
    Serial.println("\n========================================");
    Serial.println("    COMPLETE THERMISTOR CYCLE START");
    Serial.println("========================================");
    
    // Step 1: Toggle to Position 0 and Read
    Serial.println("STEP 1: Toggle to Position 0");
    set_mux_position(false);  // GPIO4 = LOW
    delay(GPIO_SETTLING_DELAY_MS);
    read_thermistor_temps("Position_0");
    
    Serial.println("\n--- Waiting between measurements ---");
    delay(15);
    
    // Step 2: Toggle to Position 1 and Read
    Serial.println("STEP 2: Toggle to Position 1");
    set_mux_position(true);   // GPIO4 = HIGH
    delay(GPIO_SETTLING_DELAY_MS);
    read_thermistor_temps("Position_1");
    
    Serial.println("\n--- Waiting between measurements ---");
    delay(15);
    
    Serial.println("========================================");
    Serial.println("    COMPLETE THERMISTOR CYCLE END");
    Serial.println("========================================\n");
}

void set_mux_position(bool mux_select) {
    current_mux_state = mux_select;
    
    bool gpio_array[5] = {true, true, false, mux_select, false}; // GPIO4 controls mux
    wakeup_sleep(TOTAL_IC);
    for (uint8_t current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        LTC6813_set_cfgr_gpio(current_ic, bms_ic, gpio_array);
    }

    wakeup_sleep(TOTAL_IC);
    LTC6813_wrcfg(TOTAL_IC, bms_ic);
    
    Serial.print("  → Mux GPIO4 set to: ");
    Serial.print(mux_select ? "HIGH" : "LOW");
    Serial.print(" (Position ");
    Serial.print(mux_select ? "1" : "0");
    Serial.println(")");
}

void read_thermistor_temps(const char* mux_label) {
    int8_t error = 0;
    
    bool gpio_array[5] = {true, true, true, current_mux_state, true}; // Preserve GPIO4 state
    bool gpioBits_b[4] = {true, true, true, true};  // GPIO 6,7,8,9 as inputs

    for (uint8_t current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        LTC6813_set_cfgr_gpio(current_ic, bms_ic, gpio_array);
        LTC6813_set_cfgrb_gpio_b(current_ic, bms_ic, gpioBits_b);
    }

    wakeup_sleep(TOTAL_IC);
    LTC6813_wrcfg(TOTAL_IC, bms_ic);
    LTC6813_wrcfgb(TOTAL_IC, bms_ic);
    wakeup_sleep(TOTAL_IC);
    delay(ADC_SETTLING_DELAY_MS);
    
    LTC6813_adax(ADC_CONVERSION_MODE, AUX_CH_TO_CONVERT);
    wakeup_sleep(TOTAL_IC);
    LTC6813_pollAdc();

    error = LTC6813_rdaux(NO_OF_REG, TOTAL_IC, bms_ic);
    check_error(error);

    Serial.print("  📊 Thermistor Readings (");
    Serial.print(mux_label);
    Serial.println("):");

    for (int current_ic = 0; current_ic < TOTAL_IC; current_ic++) {
        Serial.print("     IC "); Serial.print(current_ic + 1); Serial.print(": ");
        
        int gpio_indices[] = {0, 1, 2, 5, 6, 7, 8, 9};  // GPIOs 1,2,6,7,8,9
        
        for (int j = 0; j < 8; j++) {
            int i = gpio_indices[j];
            float voltage = bms_ic[current_ic].aux.a_codes[i] * 0.0001;
            
            if (voltage <= 0.01 || voltage >= 4.99) {
                Serial.print("T");
                Serial.print(i + 1);
                Serial.print(": ERROR, ");
                continue;
            }

            float thermistor_resistance = (REFERENCE_RESISTANCE * voltage) / (5.0 - voltage);
            float ln_ratio = log(thermistor_resistance / NOMINAL_RESISTANCE);
            float temp_kelvin = 1.0 / ((1.0 / NOMINAL_TEMPERATURE) + (ln_ratio / BETA_COEFFICIENT));
            float temperature_celsius = temp_kelvin - 273.15;
            
            Serial.print("T");
            Serial.print(i + 1);
            Serial.print(":");
            Serial.print(temperature_celsius, 1);
            Serial.print("°C, ");

            // ✅ Check safety limits
            check_temp_limits(temperature_celsius, i + 1);
        }
        Serial.println();
    }
}

void check_temp_limits(float temperature, int thermistor_number) {
    if (temperature < 20.0) {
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

void check_error(int error) {
    if (error == -1) {
        Serial.println(F("A PEC error was detected in the received data"));
    }
}