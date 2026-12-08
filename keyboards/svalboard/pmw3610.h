// Copyright 2026 Morgan Venable
// SPDX-License-Identifier: GPL-2.0-or-later
//
// PixArt PMW3610 trackball sensor on the pointing connector, three-wire SPI.
//
// The PMW3610 has one data line (SDIO) where the PMW3360/PMW3389 have MOSI and MISO.
// It sits on the trackball's pins: nCS GP25, SCLK GP26, SDIO GP27 (the PMW33xx MOSI),
// MOTION GP23 (active low). GP24, the PMW33xx MISO, is not used. The SPI hardware can't
// turn its data line around, so this driver bit-bangs the bus: SPI mode 3, MSB first,
// about 500 kHz (the sensor takes up to 2 MHz). GP27 drives the address and write data
// and is released (input with pull-up) for the bytes the sensor sends back.
// Registers and timings: PixArt PMW3610DM-SUDU datasheet.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Registers (page 0 unless noted).
#define PMW3610_REG_PRODUCT_ID 0x00
#define PMW3610_REG_REVISION_ID 0x01
#define PMW3610_REG_MOTION 0x02
#define PMW3610_REG_DELTA_X_L 0x03
#define PMW3610_REG_DELTA_Y_L 0x04
#define PMW3610_REG_DELTA_XY_H 0x05
#define PMW3610_REG_SQUAL 0x06
#define PMW3610_REG_PERFORMANCE 0x11
#define PMW3610_REG_BURST_READ 0x12
#define PMW3610_REG_RUN_DOWNSHIFT 0x1B
#define PMW3610_REG_REST1_RATE 0x1C
#define PMW3610_REG_REST1_DOWNSHIFT 0x1D
#define PMW3610_REG_OBSERVATION 0x2D
#define PMW3610_REG_POWER_UP_RESET 0x3A
#define PMW3610_REG_SHUTDOWN 0x3B
#define PMW3610_REG_INV_PRODUCT_ID 0x3F
#define PMW3610_REG_SPI_CLK_ON_REQ 0x41
#define PMW3610_REG_SPI_PAGE 0x7F   // 0xFF selects page 1, 0x00 page 0
#define PMW3610_REG_RES_STEP_P1 0x05 // page 1: bits 4-0 CPI / 200, bit 6 invert X, bit 5 invert Y

#define PMW3610_PRODUCT_ID 0x3E
#define PMW3610_INV_PRODUCT_ID 0xC1
#define PMW3610_POWER_UP_RESET 0x5A
#define PMW3610_SPI_CLK_ON 0xBA
#define PMW3610_SPI_CLK_OFF 0xB5
#define PMW3610_PAGE1 0xFF
#define PMW3610_PAGE0 0x00
#define PMW3610_MOTION_MOT 0x80
#define PMW3610_RES_STEP_MASK 0x1F

// PERFORMANCE: the low nibble 0x0D is the power-up setting; the high nibble 0xF forces run mode, so the sensor never steps down into its
// rest modes. Rest modes are off unless the pointer rest setting turns them on.
#define PMW3610_PERFORMANCE_REST 0x0D
#define PMW3610_PERFORMANCE_AWAKE 0xFD
#define PMW3610_RUN_DOWNSHIFT_INIT 0x04
#define PMW3610_REST1_RATE_INIT 0x04
#define PMW3610_REST1_DOWNSHIFT_INIT 0x0F
#define PMW3610_OBSERVATION_OK 0x0F // bits the sensor sets again within 10 ms when it runs

#define PMW3610_CPI_STEP 200
#define PMW3610_CPI_MIN 200
#define PMW3610_CPI_MAX 3200

// Timings in us, rounded up from the datasheet (tNCS-SCLK 120 ns, tSRAD 4 us,
// tSCLK-NCS 10 us after a write, tSWW 30 us, tSWR 20 us, tSRW/tSRR 1 us, tBEXIT 250 ns).
#define PMW3610_T_NCS_SCLK 1
#define PMW3610_T_SRAD 5
#define PMW3610_T_SCLK_NCS_WRITE 12
#define PMW3610_T_SWX 32 // after a write, before the next read or write
#define PMW3610_T_SRX 2  // after a read
#define PMW3610_T_CLK_ON 300 // after SPI_CLK_ON_REQ
#define PMW3610_RESET_MS 10
#define PMW3610_OBSERVATION_MS 10

// The register value for a CPI: steps of 200, rounded to the nearest, 200-3200 (1-16).
uint8_t pmw3610_cpi_to_step(uint16_t cpi);
uint16_t pmw3610_step_to_cpi(uint8_t step);

// One burst read: Motion, Delta_X_L, Delta_Y_L, Delta_XY_H. True when the sensor saw
// motion; the deltas are 12-bit two's complement, sign-extended.
typedef struct {
    uint8_t motion;
    int16_t dx, dy;
} pmw3610_burst_t;
bool pmw3610_parse_burst(const uint8_t buf[4], pmw3610_burst_t *out);

// The sensor's deltas as pointer motion on the Svalboard trackball mount. The PMW33xx
// trackball turns them x = -dY, y = -dX (trackball/trackball.c); the PMW3610's X counts
// the other way on the same mount, so here x = +dY, y = -dX. The hand's rotation and
// invert settings apply after this, as for every module.
void pmw3610_orient(const pmw3610_burst_t *b, int16_t *x, int16_t *y);

// The bus (blocking, bit-banged).
uint8_t pmw3610_read(uint8_t reg);
void    pmw3610_write(uint8_t reg, uint8_t value); // no SPI clock request: callers wrap it
void    pmw3610_write_clocked(uint8_t reg, uint8_t value); // SPI_CLK_ON_REQ on, the write, off
void    pmw3610_burst(uint8_t *buf, uint8_t len);
void    pmw3610_release_pins(void);

// The start: power-up reset, Product_ID, observation self-test, motion registers read once,
// PERFORMANCE and the downshift registers, then the CPI. What a failed start got to:
enum pmw3610_start_result {
    PMW3610_START_OK = 0,
    PMW3610_START_NO_ID = 1,          // Product_ID or Inverse_Product_ID wrong after the reset
    PMW3610_START_OBSERVATION = 2,    // OBSERVATION didn't come back 0x0F
    PMW3610_START_CPI = 3,            // RES_STEP didn't hold the CPI written
};
uint8_t pmw3610_start(uint16_t cpi, bool rest);

// Writes the CPI (page 1 RES_STEP, keeping the invert bits) and reads it back; true when it
// holds the step written. *step_out (optional) gets what the register holds.
bool    pmw3610_set_cpi(uint16_t cpi, uint8_t *step_out);
uint8_t pmw3610_read_res_step(void);
// PERFORMANCE for the rest setting.
void pmw3610_set_rest(bool rest);
