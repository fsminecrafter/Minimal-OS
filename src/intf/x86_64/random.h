#ifndef RANDOM_H
#define RANDOM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * The kernel's random numbers, also used for keys (TLS, SYS_RANDOM).
 *
 * A ChaCha20 generator with a 256-bit state (MinimaSSL's drbg.h) whose key
 * changes after every request. It is seeded at boot from RDSEED/RDRAND, the
 * clock and timing jitter; every request mixes RDRAND in again, and key
 * presses and network packets add their timing.
 *
 * Without RDRAND the seed rests on timing alone, which may be guessable
 * early after boot, above all in a virtual machine. random_has_hardware()
 * says which case it is, so code that makes long-lived keys can warn.
 */

void random_init(void);

// True if RDRAND is available and being mixed in.
bool random_has_hardware(void);

// Stir additional entropy into the pool (interrupt timings, key
// presses, packet arrival times - anything the attacker does not
// control completely).
void random_add_entropy(uint64_t value);

uint64_t random_u64(void);

// Fills buf with len random bytes. Always succeeds.
void random_bytes(void* buf, size_t len);

#endif // RANDOM_H
