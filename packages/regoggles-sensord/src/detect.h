/* detect — software tap / freefall / orientation detectors running on the
 * merged stream samples. Thresholds are #defines: tune on hardware, then
 * replace with the LSM6DSVQ hardware FSM (event pins) at RTOS/chip
 * bring-up — the events and payloads (docs/api/objects/sensor.md) stay. */
#pragma once
#include <stdint.h>

struct detect_state {
	/* tap: arm on spike, fire on release inside the window */
	double tap_armed_mag;
	uint64_t tap_armed_ns;
	char tap_axis;
	/* freefall: |a| below threshold sustained, rearm above */
	uint64_t ff_started_ns;
	int in_freefall;
	/* orientation: candidate must be stable before it is published */
	char orient[16];
	char orient_cand[16];
	uint64_t orient_cand_ns;
	/* per-type event floor (rate limiting) */
	uint64_t last_tap_ns, last_ff_ns, last_or_ns;
	int imu;
};

void detect_init(struct detect_state *st, int imu);

/* Feed one merged sample (LSB units + chip scale). Emits sensor.imu.*
 * events via ubus when thresholds trip. */
void detect_feed(struct detect_state *st, const int16_t row[7],
		 double accel_scale, uint64_t ts_ns);
