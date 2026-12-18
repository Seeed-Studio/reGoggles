/* rg_ring — bounded drop-oldest sample ring (docs/development/services-and-ipc.md:
 * device buffer, 512 IMU samples ≈ 0.5 s @ 960 Hz; overflow drops the
 * OLDEST row and counts it). */
#pragma once
#include <stdint.h>

#define RG_RING_ROWS 512

struct rg_ring {
	int16_t row[RG_RING_ROWS][7];    /* gx gy gz ax ay az temp (LSB) */
	uint64_t ts[RG_RING_ROWS];
	unsigned head;                   /* next write slot */
	unsigned count;
	uint32_t dropped;                /* rows displaced by overflow */
	uint64_t last_overflow_evt_ns;   /* sync.lost rate-limit (1/s) */
};

void rg_ring_init(struct rg_ring *r);

/* Push one row. Returns 1 if an older row was displaced (overflow). */
int rg_ring_push(struct rg_ring *r, const int16_t row[7], uint64_t ts_ns);

/* Iterate rows oldest → newest; cb returns 0 to keep going. */
void rg_ring_foreach(struct rg_ring *r,
		     int (*cb)(const int16_t row[7], uint64_t ts, void *priv),
		     void *priv);
