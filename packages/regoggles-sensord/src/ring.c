/* rg_ring — bounded drop-oldest sample ring. */
#include <string.h>
#include "ring.h"

void rg_ring_init(struct rg_ring *r)
{
	memset(r, 0, sizeof(*r));
}

int rg_ring_push(struct rg_ring *r, const int16_t row[7], uint64_t ts_ns)
{
	int overflowed = r->count == RG_RING_ROWS;
	if (!overflowed)
		r->count++;
	/* when full, head points at the OLDEST row — overwrite it */
	memcpy(r->row[r->head], row, sizeof(r->row[0]));
	r->ts[r->head] = ts_ns;
	r->head = (r->head + 1) % RG_RING_ROWS;
	if (overflowed)
		r->dropped++;
	return overflowed;
}

void rg_ring_foreach(struct rg_ring *r,
		     int (*cb)(const int16_t row[7], uint64_t ts, void *priv),
		     void *priv)
{
	/* oldest slot = (head - count) mod ROWS */
	unsigned i = (r->head + RG_RING_ROWS - r->count) % RG_RING_ROWS;
	for (unsigned k = 0; k < r->count; k++) {
		if (!cb(r->row[i], r->ts[i], priv))
			return;
		i = (i + 1) % RG_RING_ROWS;
	}
}
