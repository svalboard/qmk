// Host stand-in (tests/sval_split/test_slave_rx.c): one thread, no lock.
#pragma once
#define split_shared_memory_lock_autounlock() \
    do {                                      \
    } while (0)
