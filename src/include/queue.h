// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <pthread.h>
#include <stdint.h>

/*
 * implementation of a lock-free single-popper multiple-pusher thread-safe
 * queue
 */
typedef struct queue_s {
	_Atomic(void*)* items;
	// length of items - 1 (length is always a power of 2)
	uint32_t len_mask;

	// the position of the next element to be inserted (modulo len)
	_Atomic(uint32_t) __attribute__((aligned(8))) pos;
	// the position of the head, i.e. the next element to be popped (modulo len)
	uint32_t __attribute__((aligned(8))) head;

	pthread_cond_t empty_cond;
	pthread_mutex_t e_lock;
} queue_t;


/*
 * initializes the queue with the given length
 */
int queue_init(queue_t* q, uint32_t q_len);

/*
 * frees resources allocated by the queue
 */
void queue_free(queue_t* q);

/*
 * push an item to the back of the queue
 *
 * note that if something tries pushing to the queue when it is at capacity, it
 * results in undefined behavior
 */
void queue_push(queue_t* q, void* item);

/*
 * attempts to pop an item from the end of the queue, returning that item on
 * success and returning NULL if the queue is empty
 */
void* queue_pop(queue_t* q);

