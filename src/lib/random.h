/*
 * random.h - random bytes for secrets (password salts).
 *
 * The CPU's own generator (RDRAND) when it has one; mixed, always, with a
 * pool stirred by things that are hard to predict from outside: the
 * time-stamp counter at every key press and mouse move, and at each call.
 * The pool goes through SHA-256, so what comes out says nothing about
 * what went in.
 */
#ifndef LIB_RANDOM_H
#define LIB_RANDOM_H

#include <stddef.h>
#include <stdint.h>

void random_bytes(void *out, size_t size);

/* Stir the pool (cheap; callable from interrupt handlers). */
void random_note_event(uint64_t value);

#endif
