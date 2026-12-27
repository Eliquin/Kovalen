/*
 * transfer_jobs.h - the panel's list of transferk's jobs, the pure part
 * (transfer_jobs.c): what transferk's TX_WATCH_STATES events and the
 * watch's answer do to the list the panel's Transfers item is drawn from.
 *
 * Pure on purpose: no desktop state, no system calls - so the host check
 * (tests/host/transfer_jobs_test.c) runs it with the sanitizers, and the
 * desktop (transfers.c) only feeds it what arrives on its port.
 */
#ifndef DESKTOP_TRANSFER_JOBS_H
#define DESKTOP_TRANSFER_JOBS_H

#include <stdbool.h>
#include <stdint.h>

#include "transfer/protocol.h"

struct tjobs {
    struct { uint64_t job; uint8_t state; uint32_t gen; } jobs[TX_JOBS_MAX];
    uint32_t count;
    uint32_t gen;                   /* raised by each watch turned on */
};

/* A state the panel counts (queued, running, paused, waiting for you). */
bool tjobs_active_state(uint8_t state);

/* A watch was turned on: what is told from now on belongs to it. */
void tjobs_seed_begin(struct tjobs *t);

/* transferk told a job's state. A new job always gets a place: when the
 * list is full, an ended job's or else the one heard of longest ago (the
 * list can hold jobs transferk has since dropped, which sends nothing). */
void tjobs_told(struct tjobs *t, uint64_t job, uint8_t state);

/* The watch's answer: `told` of `there` jobs were sent. Only if none was
 * lost are the jobs not heard of since tjobs_seed_begin forgotten. True
 * if the list changed. */
bool tjobs_seed_end(struct tjobs *t, uint32_t told, uint32_t there);

uint32_t tjobs_active(const struct tjobs *t);
bool     tjobs_waiting(const struct tjobs *t);

#endif
