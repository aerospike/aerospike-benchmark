// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>
#include <stdint.h>


// the approximate number of records to average over
#define DYN_THROTTLE_N 20
// the weight that new records have in moving the avg_fn_delay
#define DYN_THROTTLE_ALPHA (1.f / DYN_THROTTLE_N)


typedef struct dyn_throttle_s {
	// the number of records that have been recorded
	uint64_t n_records;

	// the last record that was recorded + the sleep time returned
	uint64_t last_rec;

	// the target period (i.e. average units of time between records)
	float target_period;

	// a rolling average of the excess amount of time between records not
	// accounted for by the pausing
	float avg_fn_delay;
} dyn_throttle_t;


int dyn_throttle_init(dyn_throttle_t*, float target_period);

// nothing needs to be done for free
#define dyn_throttle_free(thr)

/*
 * sets the throttler last_rec such that the next call to dyn_throttle_pause_for
 * with parameter "next_rec" won't affect the learned avg_fn_delay
 */
void dyn_throttle_reset_time(dyn_throttle_t*, uint64_t next_rec);

/*
 * records the time "rec" in the time history table and returns the amount of
 * time to pause for (in the same units as rec)
 */
uint64_t dyn_throttle_pause_for(dyn_throttle_t*, uint64_t rec);



