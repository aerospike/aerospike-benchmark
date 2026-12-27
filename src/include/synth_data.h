// Copyright 2026 Aerospike
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdint.h>


typedef struct synth_dict_s {
	const char* pool;
	const uint32_t* off;
	uint32_t n;
	uint32_t max_len;
} synth_dict_t;


static inline const char*
synth_dict_word(const synth_dict_t* d, uint32_t i, uint32_t* len)
{
	*len = d->off[i + 1] - d->off[i] - 1;
	return d->pool + d->off[i];
}

static inline uint32_t
synth_dict_index(const synth_dict_t* d, uint32_t r)
{
	return (uint32_t) (((uint64_t) r * d->n) >> 32);
}

#include <synth_data_tables.h>
