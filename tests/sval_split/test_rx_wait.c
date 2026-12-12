// The half without USB's DMA wait (platforms/chibios/drivers/vendor/RP/RP2040/
// serial_rx_wait.h): when it gives up on a buffer. Times in microseconds.
#include <assert.h>
#include <stdio.h>
#include "serial_rx_wait.h"

#define BYTE_US 10U
#define QUIET_US 3000U

// A buffer of size bytes whose byte i arrives at at(i), looked at every us
// from t0 (wrapping) until the wait ends. Returns the result; *end: when.
static serial_rx_wait_result_t run(uint32_t t0, uint32_t size, uint32_t (*at)(uint32_t i), uint32_t *end) {
    serial_rx_wait_t w = serial_rx_wait_init(t0, size, BYTE_US, QUIET_US);
    for (uint32_t dt = 0;; dt++) {
        uint32_t got = 0;
        while (got < size && at(got) <= dt)
            got++;
        serial_rx_wait_result_t r = serial_rx_wait_step(&w, got < size, size - got, false, t0 + dt);
        if (r != SERIAL_RX_WAIT_MORE) {
            *end = dt;
            return r;
        }
        assert(dt < 100000);
    }
}

static uint32_t line_rate(uint32_t i) {
    return 15 + i * BYTE_US;
} // at once, back to back
static uint32_t late_start(uint32_t i) {
    return 2900 + i * BYTE_US;
} // the first byte 2.9 ms late
static uint32_t stall(uint32_t i) {
    return i < 100 ? 15 + i * BYTE_US : 1u << 30;
} // the master stops at 100
static uint32_t trickle(uint32_t i) {
    return 15 + i * 2000U;
} // a byte every 2 ms, never quiet 3 ms
static uint32_t gap_mid(uint32_t i) {
    return 15 + i * BYTE_US + (i >= 100 ? 2500U : 0U);
} // one 2.5 ms pause

int main(void) {
    uint32_t end;
    for (int wrap = 0; wrap < 2; wrap++) {
        uint32_t t0 = wrap ? 0xFFFFF000u : 1000u; // across the 32-bit timer's wrap
        // A 248-byte updater frame at line rate (2.5 ms) and a 25-byte ping.
        assert(run(t0, 248, line_rate, &end) == SERIAL_RX_WAIT_DONE && end == 15 + 247 * BYTE_US);
        assert(run(t0, 25, line_rate, &end) == SERIAL_RX_WAIT_DONE);
        // Its first byte 2.9 ms late: still within 3 ms of the start.
        assert(run(t0, 25, late_start, &end) == SERIAL_RX_WAIT_DONE);
        // The master stops after 100 bytes: fails 3 ms after the last one.
        assert(run(t0, 248, stall, &end) == SERIAL_RX_FAILED && end == stall(99) + QUIET_US + 1);
        // One 2.5 ms pause inside a frame: never 3 ms quiet, within the cap.
        assert(run(t0, 248, gap_mid, &end) == SERIAL_RX_WAIT_DONE);
        // Bytes every 2 ms: never quiet 3 ms, so only the cap ends it, at
        // twice the buffer's wire time plus 3 ms (25 bytes: 3.5 ms).
        assert(run(t0, 25, trickle, &end) == SERIAL_RX_FAILED && end == 2 * 25 * BYTE_US + QUIET_US + 1);
        assert(run(t0, 248, trickle, &end) == SERIAL_RX_FAILED && end == 2 * 248 * BYTE_US + QUIET_US + 1);
    }
    // Stopped with bytes still to come (an abort), and a framing error.
    serial_rx_wait_t w = serial_rx_wait_init(0, 10, BYTE_US, QUIET_US);
    assert(serial_rx_wait_step(&w, false, 3, false, 50) == SERIAL_RX_FAILED);
    w = serial_rx_wait_init(0, 10, BYTE_US, QUIET_US);
    assert(serial_rx_wait_step(&w, true, 9, true, 20) == SERIAL_RX_FAILED);
    // An error fails a finished channel too: a lost byte let the next
    // transaction's first byte complete the count, so the buffer is shifted.
    w = serial_rx_wait_init(0, 10, BYTE_US, QUIET_US);
    assert(serial_rx_wait_step(&w, false, 0, true, 120) == SERIAL_RX_FAILED);
    w = serial_rx_wait_init(0, 4, BYTE_US, QUIET_US);
    assert(serial_rx_wait_step(&w, false, 0, true, 50) == SERIAL_RX_FAILED);
    w = serial_rx_wait_init(0, 4, BYTE_US, QUIET_US);
    assert(serial_rx_wait_step(&w, false, 0, false, 50) == SERIAL_RX_WAIT_DONE);
    printf("test_rx_wait: ok\n");
    return 0;
}
