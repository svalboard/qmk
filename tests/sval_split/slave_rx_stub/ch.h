// Host stand-in for ChibiOS, enough for platforms/chibios/drivers/serial_protocol.c
// (tests/sval_split/test_slave_rx.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define unlikely(x) __builtin_expect(!!(x), 0)
#define HIGHPRIO 255
#define THD_WORKING_AREA(name, size) uint8_t name[size]
#define THD_FUNCTION(name, arg) void name(void *arg)
#define chRegSetThreadName(name) ((void)(name))
static inline void chThdCreateStatic(void *wa, size_t size, int prio, void (*fn)(void *), void *arg) {
    (void)wa, (void)size, (void)prio, (void)fn, (void)arg;
}
