// Host stand-in for drivers/serial.h and the parts of transactions.h that
// serial_protocol.c uses (tests/sval_split/test_slave_rx.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "transaction_id_define.h"

typedef void (*slave_callback_t)(uint8_t initiator2target_buffer_size, const void *initiator2target_buffer, uint8_t target2initiator_buffer_size, void *target2initiator_buffer);

typedef struct {
    uint8_t          initiator2target_buffer_size;
    uint16_t         initiator2target_offset;
    uint8_t          target2initiator_buffer_size;
    uint16_t         target2initiator_offset;
    slave_callback_t slave_callback;
} split_transaction_desc_t;

extern split_transaction_desc_t split_transaction_table[NUM_TOTAL_TRANSACTIONS];
extern uint8_t                  split_shmem[4096];

#define split_trans_initiator2target_buffer(trans) (split_shmem + (trans)->initiator2target_offset)
#define split_trans_target2initiator_buffer(trans) (split_shmem + (trans)->target2initiator_offset)
#define serial_dprintf(...) \
    do {                    \
    } while (0)

void soft_serial_initiator_init(void);
void soft_serial_target_init(void);
bool soft_serial_transaction(int sstd_index);
