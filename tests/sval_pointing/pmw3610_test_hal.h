// Host test pins for pmw3610.c: a simulated PMW3610 on the three-wire bus (pmw3610_test.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef uint8_t pin_t;
enum { GP25 = 25, GP26 = 26, GP27 = 27 };
#define PMW3610_CS_PIN GP25
#define PMW3610_SCLK_PIN GP26
#define PMW3610_SDIO_PIN GP27

void pin_release(pin_t pin);
void pin_drive(pin_t pin, bool high);
void pin_set(pin_t pin, bool high);
bool pin_read(pin_t pin);
void p3610_wait_us(uint32_t us);
#define p3610_wait_ms(ms) p3610_wait_us((uint32_t)(ms) * 1000u)
