// Copyright 2026 Svalboard
// SPDX-License-Identifier: GPL-2.0-or-later

// Svalboard: when the half without USB gives up on a buffer it takes by DMA
// (serial_vendor.c, SERIAL_PIO_RX_DMA). Kept apart so the host test
// (tests/sval_split/test_rx_wait.c) runs the same rules.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t start_us; // when the wait began
    uint32_t last_us;  // when the channel was last seen to take a byte
    uint32_t left;     // the bytes it still had to take then
    uint32_t quiet_us; // give up this long after the last byte
    uint32_t cap_us;   // and this long after the start, whatever comes
} serial_rx_wait_t;

typedef enum { SERIAL_RX_WAIT_MORE, SERIAL_RX_WAIT_DONE, SERIAL_RX_FAILED } serial_rx_wait_result_t;

// A buffer of size bytes, byte_us each on the wire, with now the time the
// wait begins: quiet_us after the last byte (the master gave up, or a byte was
// lost), and at most twice the buffer's time on the wire plus quiet_us in all
// (bytes that trickle in, never quiet for long, are no buffer either).
static inline serial_rx_wait_t serial_rx_wait_init(uint32_t now, uint32_t size, uint32_t byte_us, uint32_t quiet_us) {
    return (serial_rx_wait_t){now, now, size, quiet_us, 2U * size * byte_us + quiet_us};
}

// One look at the channel: busy, the bytes it still has to take, a framing or
// break error since it was armed, and the time (wrapping microseconds).
static inline serial_rx_wait_result_t serial_rx_wait_step(serial_rx_wait_t *w, bool busy, uint32_t left, bool error, uint32_t now) {
    // An error first: a lost byte lets the next byte complete the count, so a
    // finished channel with an error holds bytes shifted by one.
    if (error) return SERIAL_RX_FAILED;
    if (!busy) return left == 0U ? SERIAL_RX_WAIT_DONE : SERIAL_RX_FAILED;
    if (left != w->left) { // a byte came: the quiet time starts again
        w->left    = left;
        w->last_us = now;
    }
    if (now - w->last_us > w->quiet_us || now - w->start_us > w->cap_us) return SERIAL_RX_FAILED;
    return SERIAL_RX_WAIT_MORE;
}
