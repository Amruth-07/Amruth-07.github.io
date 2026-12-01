/*
 * Li-ion Battery Management System (reference firmware)
 * Controller : STM32F103C8T6
 * Language   : Embedded C / STM32Cube HAL
 *
 * This is a configurable learning/reference implementation for a 5S Li-ion
 * pack using an INA219 voltage/current monitor and a DS18B20 temperature
 * sensor. It demonstrates pack-level monitoring and latched cutoff logic.
 *
 * IMPORTANT:
 * - It is NOT a safety-certified BMS and must never be the only protection
 *   used on a lithium battery pack.
 * - This code measures total pack voltage; it does not measure each cell
 *   individually and does not perform cell balancing.
 * - Verify all limits from the exact cell datasheet and pack design.
 * - This example uses a 0.1 ohm shunt and 320 mV PGA range; that gives
 *   an approximate 3.2 A shunt-voltage measurement ceiling. The 3.0 A
 *   demonstration threshold is intentionally below that ceiling.
 * - Verify INA219 shunt value, bus-voltage rating, current direction and
 *   calibration against your actual module before using the measurements.
 * - The MCU pin controls a suitable external driver/enable input. Do not
 *   connect a battery load or a MOSFET power gate directly without a proper
 *   driver and a correctly designed power path.
 *
 * CubeMX setup assumed by this example:
 *   I2C1      : PB6=SCL, PB7=SDA, 100 or 400 kHz
 *   DS18B20   : PA8, GPIO output open-drain, external 4.7k pull-up to 3.3V
 *   BMS_ENABLE: PB0, GPIO output, LOW at reset = power path disabled
 *   BUZZER    : PB1, GPIO output to a suitable buzzer driver
 *   INA219    : I2C address 0x40 (A0/A1 address pins at default setting)
 *
 * Add this file's functions to an STM32CubeIDE project. The generated
 * main.h, I2C initialisation, clock setup and GPIO setup are required.
 * Configure the GPIO labels below in CubeMX to match your own wiring.
 */

#include "main.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>

extern I2C_HandleTypeDef hi2c1;
extern void SystemClock_Config(void);
extern void MX_GPIO_Init(void);
extern void MX_I2C1_Init(void);

/* ----------------------- User hardware configuration -------------------- */
#define DS18B20_GPIO_Port       GPIOA
#define DS18B20_Pin             GPIO_PIN_8

#define BMS_ENABLE_GPIO_Port    GPIOB
#define BMS_ENABLE_Pin          GPIO_PIN_0
#define BUZZER_GPIO_Port        GPIOB
#define BUZZER_Pin              GPIO_PIN_1

/* Example pack: five Li-ion cells connected in series (5S). */
#define BMS_SERIES_CELLS        5.0f
#define CELL_OVERVOLTAGE_V      4.20f   /* example only; confirm cell datasheet */
#define CELL_UNDERVOLTAGE_V     3.00f   /* example only; confirm cell datasheet */
#define PACK_OVERVOLTAGE_V      (BMS_SERIES_CELLS * CELL_OVERVOLTAGE_V)
#define PACK_UNDERVOLTAGE_V     (BMS_SERIES_CELLS * CELL_UNDERVOLTAGE_V)

#define MAX_ABSOLUTE_CURRENT_A  3.00f   /* example only; keep within 320 mV / 0.1 ohm sensor range */
#define MAX_TEMPERATURE_C       60.0f   /* example only; set from cell datasheet */

/* INA219 module calibration assumptions. Check the actual breakout board. */
#define INA219_ADDRESS          (0x40U << 1)
#define INA219_REG_CONFIG       0x00U
#define INA219_REG_SHUNT_V      0x01U
#define INA219_REG_BUS_V        0x02U
#define INA219_REG_POWER        0x03U
#define INA219_REG_CURRENT      0x04U
#define INA219_REG_CALIBRATION  0x05U
#define INA219_SHUNT_OHMS       0.100f
#define INA219_CURRENT_LSB_A    0.001f
#define INA219_CONFIG_VALUE     0x399FU
#define INA219_I2C_TIMEOUT_MS   100U

#define BMS_ENABLE_ACTIVE_LEVEL GPIO_PIN_SET
#define BMS_ENABLE_INACTIVE_LEVEL GPIO_PIN_RESET
#define BUZZER_ACTIVE_LEVEL     GPIO_PIN_SET
#define BUZZER_INACTIVE_LEVEL  GPIO_PIN_RESET

#define SAMPLE_PERIOD_MS       100U
#define DS18B20_CONVERSION_MS  750U
#define DS18B20_REFRESH_MS     1000U

/* ------------------------------ Data types ------------------------------- */
typedef enum
{
    BMS_FAULT_NONE = 0,
    BMS_FAULT_SENSOR_COMMUNICATION,
    BMS_FAULT_PACK_OVERVOLTAGE,
    BMS_FAULT_PACK_UNDERVOLTAGE,
    BMS_FAULT_OVERCURRENT,
    BMS_FAULT_OVERTEMPERATURE
} BMS_Fault_t;

/* Watch this variable in the debugger to identify the latched fault. */
volatile BMS_Fault_t g_bmsFault = BMS_FAULT_NONE;

static float g_packVoltage_V = 0.0f;
static float g_packCurrent_A = 0.0f;
static float g_temperature_C = 0.0f;
static bool  g_temperatureValid = false;
static bool  g_temperatureConversionPending = false;
static uint32_t g_temperatureConversionStarted = 0U;
static uint32_t g_temperatureLastRead = 0U;

/* -------------------------- Microsecond timing --------------------------- */
static void DWT_DelayInit(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static void Delay_us(uint32_t microseconds)
{
    const uint32_t cyclesPerUs = SystemCoreClock / 1000000U;
    const uint32_t start = DWT->CYCCNT;
    const uint32_t waitCycles = microseconds * cyclesPerUs;

    while ((uint32_t)(DWT->CYCCNT - start) < waitCycles)
    {
        /* Busy wait for short 1-Wire timing slots. */
    }
}

/* ------------------------------- GPIO ------------------------------------ */
static void BMS_SetPowerPath(bool enable)
{
    HAL_GPIO_WritePin(BMS_ENABLE_GPIO_Port,
                      BMS_ENABLE_Pin,
                      enable ? BMS_ENABLE_ACTIVE_LEVEL : BMS_ENABLE_INACTIVE_LEVEL);
}

static void Buzzer_Set(bool enable)
{
    HAL_GPIO_WritePin(BUZZER_GPIO_Port,
                      BUZZER_Pin,
                      enable ? BUZZER_ACTIVE_LEVEL : BUZZER_INACTIVE_LEVEL);
}

static void BMS_LatchFault(BMS_Fault_t fault)
{
    if (g_bmsFault == BMS_FAULT_NONE)
    {
        g_bmsFault = fault;
    }

    /* Fail safe: any latched fault disables the external power-path driver. */
    BMS_SetPowerPath(false);
    Buzzer_Set(true);
}

/* ------------------------------- INA219 ---------------------------------- */
static bool INA219_WriteRegister(uint8_t reg, uint16_t value)
{
    uint8_t data[2];
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)(value & 0xFFU);

    return HAL_I2C_Mem_Write(&hi2c1,
                             INA219_ADDRESS,
                             reg,
                             I2C_MEMADD_SIZE_8BIT,
                             data,
                             sizeof(data),
                             INA219_I2C_TIMEOUT_MS) == HAL_OK;
}

static bool INA219_ReadRegister(uint8_t reg, uint16_t *value)
{
    uint8_t data[2] = {0U, 0U};

    if (value == NULL)
    {
        return false;
    }

    if (HAL_I2C_Mem_Read(&hi2c1,
                         INA219_ADDRESS,
                         reg,
                         I2C_MEMADD_SIZE_8BIT,
                         data,
                         sizeof(data),
                         INA219_I2C_TIMEOUT_MS) != HAL_OK)
    {
        return false;
    }

    *value = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
    return true;
}

static bool INA219_Init(void)
{
    const float calibrationFloat = 0.04096f /
                                   (INA219_CURRENT_LSB_A * INA219_SHUNT_OHMS);
    const uint16_t calibration = (uint16_t)(calibrationFloat + 0.5f);

    if (!INA219_WriteRegister(INA219_REG_CONFIG, INA219_CONFIG_VALUE))
    {
        return false;
    }

    if (!INA219_WriteRegister(INA219_REG_CALIBRATION, calibration))
    {
        return false;
    }

    HAL_Delay(2U);
    return true;
}

static bool INA219_ReadMeasurements(float *busVoltage_V, float *current_A)
{
    uint16_t busRegister = 0U;
    uint16_t currentRegister = 0U;

    if ((busVoltage_V == NULL) || (current_A == NULL))
    {
        return false;
    }

    if (!INA219_ReadRegister(INA219_REG_BUS_V, &busRegister) ||
        !INA219_ReadRegister(INA219_REG_CURRENT, &currentRegister))
    {
        return false;
    }

    /* INA219 bus-voltage register: bits 15:3, 4 mV per bit. */
    *busVoltage_V = (float)(busRegister >> 3) * 0.004f;

    /* Current register is signed; its scale is set by the calibration above. */
    *current_A = (float)((int16_t)currentRegister) * INA219_CURRENT_LSB_A;

    return true;
}

/* ------------------------------- DS18B20 --------------------------------- */
/* The DS18B20 data line must have an external pull-up (typically 4.7kΩ). */
static void OneWire_Release(void)
{
    /* GPIO must be configured as open-drain output; SET releases the line. */
    HAL_GPIO_WritePin(DS18B20_GPIO_Port, DS18B20_Pin, GPIO_PIN_SET);
}

static bool OneWire_Reset(void)
{
    bool presence;

    HAL_GPIO_WritePin(DS18B20_GPIO_Port, DS18B20_Pin, GPIO_PIN_RESET);
    Delay_us(480U);
    OneWire_Release();
    Delay_us(70U);
    presence = (HAL_GPIO_ReadPin(DS18B20_GPIO_Port, DS18B20_Pin) == GPIO_PIN_RESET);
    Delay_us(410U);

    return presence;
}

static void OneWire_WriteBit(uint8_t bitValue)
{
    HAL_GPIO_WritePin(DS18B20_GPIO_Port, DS18B20_Pin, GPIO_PIN_RESET);

    if (bitValue != 0U)
    {
        Delay_us(6U);
        OneWire_Release();
        Delay_us(64U);
    }
    else
    {
        Delay_us(60U);
        OneWire_Release();
        Delay_us(10U);
    }
}

static uint8_t OneWire_ReadBit(void)
{
    uint8_t bitValue;

    HAL_GPIO_WritePin(DS18B20_GPIO_Port, DS18B20_Pin, GPIO_PIN_RESET);
    Delay_us(3U);
    OneWire_Release();
    Delay_us(10U);
    bitValue = (HAL_GPIO_ReadPin(DS18B20_GPIO_Port, DS18B20_Pin) == GPIO_PIN_SET) ? 1U : 0U;
    Delay_us(53U);

    return bitValue;
}

static void OneWire_WriteByte(uint8_t value)
{
    for (uint8_t bit = 0U; bit < 8U; bit++)
    {
        OneWire_WriteBit((uint8_t)(value & 0x01U));
        value >>= 1;
    }
}

static uint8_t OneWire_ReadByte(void)
{
    uint8_t value = 0U;

    for (uint8_t bit = 0U; bit < 8U; bit++)
    {
        if (OneWire_ReadBit() != 0U)
        {
            value |= (uint8_t)(1U << bit);
        }
    }

    return value;
}

static uint8_t DS18B20_CRC8(const uint8_t *data, uint8_t length)
{
    uint8_t crc = 0U;

    for (uint8_t i = 0U; i < length; i++)
    {
        uint8_t inByte = data[i];
        for (uint8_t bit = 0U; bit < 8U; bit++)
        {
            const uint8_t mix = (uint8_t)((crc ^ inByte) & 0x01U);
            crc >>= 1;
            if (mix != 0U)
            {
                crc ^= 0x8CU;
            }
            inByte >>= 1;
        }
    }

    return crc;
}

static bool DS18B20_StartConversion(void)
{
    if (!OneWire_Reset())
    {
        return false;
    }

    OneWire_WriteByte(0xCCU); /* Skip ROM: single sensor on the bus. */
    OneWire_WriteByte(0x44U); /* Convert T. */
    return true;
}

static bool DS18B20_ReadTemperature(float *temperature_C)
{
    uint8_t scratchpad[9];
    int16_t rawTemperature;

    if (temperature_C == NULL)
    {
        return false;
    }

    if (!OneWire_Reset())
    {
        return false;
    }

    OneWire_WriteByte(0xCCU); /* Skip ROM. */
    OneWire_WriteByte(0xBEU); /* Read scratchpad. */

    for (uint8_t i = 0U; i < 9U; i++)
    {
        scratchpad[i] = OneWire_ReadByte();
    }

    if (DS18B20_CRC8(scratchpad, 8U) != scratchpad[8])
    {
        return false;
    }

    rawTemperature = (int16_t)(((uint16_t)scratchpad[1] << 8) | scratchpad[0]);
    *temperature_C = (float)rawTemperature / 16.0f;

    /* Reject impossible readings and common disconnected-sensor values. */
    if ((*temperature_C < -55.0f) || (*temperature_C > 125.0f))
    {
        return false;
    }

    return true;
}

static void Temperature_Task(void)
{
    const uint32_t now = HAL_GetTick();

    if (g_bmsFault != BMS_FAULT_NONE)
    {
        return;
    }

    if (!g_temperatureConversionPending)
    {
        if (!g_temperatureValid || ((now - g_temperatureLastRead) >= DS18B20_REFRESH_MS))
        {
            if (!DS18B20_StartConversion())
            {
                BMS_LatchFault(BMS_FAULT_SENSOR_COMMUNICATION);
                return;
            }

            g_temperatureConversionPending = true;
            g_temperatureConversionStarted = now;
        }
        return;
    }

    if ((now - g_temperatureConversionStarted) >= DS18B20_CONVERSION_MS)
    {
        if (!DS18B20_ReadTemperature(&g_temperature_C))
        {
            BMS_LatchFault(BMS_FAULT_SENSOR_COMMUNICATION);
            return;
        }

        g_temperatureValid = true;
        g_temperatureConversionPending = false;
        g_temperatureLastRead = now;
    }
}

/* ---------------------------- Protection logic -------------------------- */
static void BMS_CheckProtection(void)
{
    if (g_bmsFault != BMS_FAULT_NONE)
    {
        BMS_SetPowerPath(false);
        Buzzer_Set(true);
        return;
    }

    /* Do not enable the output until a valid temperature reading is available. */
    if (!g_temperatureValid)
    {
        BMS_SetPowerPath(false);
        return;
    }

    if (g_packVoltage_V >= PACK_OVERVOLTAGE_V)
    {
        BMS_LatchFault(BMS_FAULT_PACK_OVERVOLTAGE);
    }
    else if (g_packVoltage_V <= PACK_UNDERVOLTAGE_V)
    {
        BMS_LatchFault(BMS_FAULT_PACK_UNDERVOLTAGE);
    }
    else if (fabsf(g_packCurrent_A) >= MAX_ABSOLUTE_CURRENT_A)
    {
        BMS_LatchFault(BMS_FAULT_OVERCURRENT);
    }
    else if (g_temperature_C >= MAX_TEMPERATURE_C)
    {
        BMS_LatchFault(BMS_FAULT_OVERTEMPERATURE);
    }
    else
    {
        BMS_SetPowerPath(true);
        Buzzer_Set(false);
    }
}

/* --------------------------------- main ----------------------------------- */
int main(void)
{
    uint32_t lastSampleTick = 0U;

    HAL_Init();
    SystemClock_Config();
    MX_GPIO_Init();
    MX_I2C1_Init();

    /* Set safe outputs immediately after GPIO initialisation. */
    BMS_SetPowerPath(false);
    Buzzer_Set(false);
    DWT_DelayInit();

    HAL_Delay(20U);

    if (!INA219_Init())
    {
        BMS_LatchFault(BMS_FAULT_SENSOR_COMMUNICATION);
    }

    while (1)
    {
        Temperature_Task();

        if ((HAL_GetTick() - lastSampleTick) >= SAMPLE_PERIOD_MS)
        {
            lastSampleTick = HAL_GetTick();

            if (g_bmsFault == BMS_FAULT_NONE)
            {
                if (!INA219_ReadMeasurements(&g_packVoltage_V, &g_packCurrent_A))
                {
                    BMS_LatchFault(BMS_FAULT_SENSOR_COMMUNICATION);
                }
                else
                {
                    BMS_CheckProtection();
                }
            }
            else
            {
                BMS_SetPowerPath(false);
                Buzzer_Set(true);
            }
        }

        HAL_Delay(2U);
    }
}
