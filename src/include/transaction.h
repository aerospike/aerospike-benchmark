// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

#pragma once


#include <aerospike/as_random.h>

#include <benchmark.h>


/*
 * init function for worker threads that will be handling transactions
 *
 * udata should be a pointer to a threaddata struct
 */
void* transaction_worker(void* tdata);

