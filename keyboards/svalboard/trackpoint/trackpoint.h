// TrackPoint (PS/2): press to select, the stick's own click when it is
// pressed down (its "Z tap"). trackpoint.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Off unless a build sets it: a press on the stick makes no click.
#ifndef SVAL_TP_PRESS_TO_SELECT
#    define SVAL_TP_PRESS_TO_SELECT 0
#endif

// Turns press to select on or off. The stick is set on the next pointing poll
// (the PS/2 bus is the poll's), and again whenever it resets itself.
void sval_tp_set_press_to_select(bool on);

// What sval_tp_set_press_to_select() last asked for (SVAL_TP_PRESS_TO_SELECT
// until it is called).
bool sval_tp_press_to_select(void);

// The stick's press-to-select register (0x2C) as last read back, and whether
// it reads as asked. False until the stick has been set, while a change waits
// for the poll, and when the stick didn't answer or kept the other value.
bool sval_tp_press_to_select_confirmed(uint8_t *reg);
