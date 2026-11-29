// Host stand-in (tests/sval_split/test_slave_rx.c): transactions shaped like
// the ones that failed (the 25-byte presence ping, the 16-byte RGB sync), one
// with no buffer, an updater-sized one, and the RPC range serial_protocol.c
// reads.
#pragma once

enum serial_transaction_id {
    PUT_PING,  // 25-byte buffer, no reply
    PUT_RGB,   // 16-byte buffer, no reply
    GET_STATE, // no buffer, 4-byte reply
    PUT_SHORT, // 4-byte buffer (fits the FIFO), 2-byte reply
    PUT_PAGE,  // 248-byte buffer (an updater PAGE2 frame), 2-byte reply
    PUT_RPC_INFO,
    GET_RPC_RESP_DATA,
    NUM_TOTAL_TRANSACTIONS
};
