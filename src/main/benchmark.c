/*******************************************************************************
 * Copyright 2008-2021 by Aerospike.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 ******************************************************************************/

//==========================================================
// Includes.
//

#include <stdlib.h>
#include <time.h>

#include <aerospike/aerospike_info.h>
#include <aerospike/as_config.h>
#include <aerospike/as_event.h>
#include <aerospike/as_log.h>
#include <aerospike/as_monitor.h>
#include <aerospike/as_random.h>

#include <hdr_histogram/hdr_time.h>
#include <hdr_histogram/hdr_histogram_log.h>
#include <benchmark.h>
#include <common.h>
#include <latency_output.h>
#include <transaction.h>


//==========================================================
// Forward declarations.
//

LOCAL_HELPER bool as_client_log_cb(as_log_level level, const char* func,
		const char* file, uint32_t line, const char* fmt, ...);
LOCAL_HELPER int connect_to_server(args_t* args, aerospike* client);
LOCAL_HELPER bool is_single_bin(aerospike* client, const char* namespace);
LOCAL_HELPER void add_default_tls_host(as_config *as_conf, const char* tls_name);
LOCAL_HELPER tdata_t* init_tdata(const args_t* args, cdata_t* cdata,
		thr_coord_t* coord, uint32_t t_idx);
LOCAL_HELPER void destroy_tdata(tdata_t* tdata);
LOCAL_HELPER int _run(const args_t* args, cdata_t* cdata);


//==========================================================
// Public API.
//

int
run_benchmark(args_t* args)
{
	as_error err;

	cdata_t data;
	memset(&data, 0, sizeof(cdata_t));
	data.namespace = args->namespace;
	data.set = args->set;
	data.transaction_worker_threads = args->transaction_worker_threads;
	data.compression_ratio = args->compression_ratio;
	stages_move(&data.stages, &args->stages);
	data.latency = args->latency;
	data.debug = args->debug;
	data.async_max_commands = args->async_max_commands;
	data.seed_set = args->seed_set;
	data.seed = args->seed;
	
	atomic_init(&data.read_hit_count, 0);
	atomic_init(&data.read_miss_count, 0);
	atomic_init(&data.read_timeout_count, 0);
	atomic_init(&data.read_error_count, 0);
	atomic_init(&data.write_count, 0);
	atomic_init(&data.write_miss_count, 0);
	atomic_init(&data.write_timeout_count, 0);
	atomic_init(&data.write_error_count, 0);
	atomic_init(&data.udf_count, 0);
	atomic_init(&data.udf_timeout_count, 0);
	atomic_init(&data.udf_error_count, 0);

	time_t start_time;
	hdr_timespec start_timespec;

	if (args->debug) {
		as_log_set_level(AS_LOG_LEVEL_DEBUG);
	}
	else {
		as_log_set_level(AS_LOG_LEVEL_INFO);
	}

	as_log_set_callback(as_client_log_cb);

	int ret = connect_to_server(args, &data.client);

	if (ret != 0) {
		goto cleanup1;
	}

	bool single_bin = is_single_bin(&data.client, args->namespace);

	if (single_bin) {
		data.bin_name = "";

		if (obj_spec_n_bins(&args->obj_spec) > 1) {
			fprintf(stderr, "Single bin database, but obj_spec has > 1 bin\n");
			ret = -1;
		}
	}
	else {
		data.bin_name = args->bin_name;
	}

	if (initialize_histograms(&data, args, &start_time, &start_timespec) != 0) {
		ret = -1;
		goto cleanup2;
	}

	for (uint32_t i = 0; i < data.stages.n_stages && ret == 0; i++) {
		stage_t* stage = &data.stages.stages[i];
		if (!obj_spec_bin_name_compatible(&stage->obj_spec, data.bin_name)) {
			ret = -1;
			goto cleanup3;
		}
		if (single_bin) {
			if (obj_spec_has_bin_names(&stage->obj_spec)) {
				fprintf(stderr, "Stage %u: single bin namespace, but the "
						"object spec names its bins\n", i + 1);
				ret = -1;
				goto cleanup3;
			}
			if (obj_spec_resolve_bin_names(&stage->obj_spec, data.bin_name,
					stage->bin_names) != 0) {
				ret = -1;
				goto cleanup3;
			}
		}
	}

	ret = _run(args, &data);

#ifdef __linux__
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif /* __linux__ */
	// don't worry, will be initialized (would have to make args const
	// to suppress)
	record_summary_data(&data, args, start_time, &start_timespec);
#ifdef __linux__
#pragma GCC diagnostic pop
#endif /* __linux__ */

cleanup3:
	free_histograms(&data, args);

cleanup2:
	aerospike_close(&data.client, &err);
	aerospike_destroy(&data.client);

	if (stages_contain_async(&args->stages)) {
		as_event_close_loops();
	}

cleanup1:
	free_workload_config(&data.stages);
	
	return ret;
}


//==========================================================
// Local helpers.
//

LOCAL_HELPER bool
as_client_log_cb(as_log_level level, const char* func, const char* file,
		uint32_t line, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);

	// the newline is printed apart from the message, so hold stdout until it
	// ends to keep a stats line out of the middle of it
	flockfile(stdout);
	blog_detailv(level, fmt, ap);
	printf("\n");
	funlockfile(stdout);

	va_end(ap);
	return true;
}

LOCAL_HELPER int
connect_to_server(args_t* args, aerospike* client)
{
	// closed here if connecting fails; after a connect, run_benchmark()
	// closes them
	bool loops = false;

	if (stages_contain_async(&args->stages)) {
#if AS_EVENT_LIB_DEFINED
		if (! as_event_create_loops(args->event_loop_capacity)) {
			blog_error("Failed to create asynchronous event loops\n");
			return 2;
		}
		loops = true;
#else
		blog_error("Must 'make EVENT_LIB=<libname>' to use asynchronous functions.\n");
		return 2;
#endif
	}
	
	as_config cfg;
	as_config_init(&cfg);

	if (!as_config_add_hosts(&cfg, args->hosts, args->port)) {
		blog_error("Invalid host(s) %s\n", args->hosts);
		as_config_destroy(&cfg);

		if (loops) {
			as_event_close_loops();
		}
		return 3;
	}

	if (args->tls_name != NULL) {
		add_default_tls_host(&cfg, args->tls_name);
	}

	as_config_set_user(&cfg, args->user, args->password);
	cfg.rack_aware = (args->replica == AS_POLICY_REPLICA_PREFER_RACK);
	cfg.rack_id = cfg.rack_aware ? args->rack_id : 0;
	cfg.use_shm = args->use_shm;
	cfg.conn_timeout_ms = args->conn_timeout_ms;
	cfg.login_timeout_ms = 10000;
	cfg.use_services_alternate = args->use_services_alternate;

	cfg.max_error_rate = args->max_error_rate;
	cfg.tender_interval = args->tender_interval;
	cfg.error_rate_window = args->error_rate_window;
	cfg.max_socket_idle = args->max_socket_idle;

	cfg.min_conns_per_node = args->min_conns_per_node;
	cfg.max_conns_per_node = args->max_conns_per_node;

	// Disable batch/scan/query thread pool because these commands are not used in benchmarks.
	cfg.thread_pool_size = 0;
	cfg.conn_pools_per_node = args->conn_pools_per_node;

	cfg.async_min_conns_per_node = args->async_min_conns_per_node;
	if (args->async_max_conns_per_node < (uint32_t)args->async_max_commands) {
		cfg.async_max_conns_per_node = args->async_max_commands;
	} else {
		cfg.async_max_conns_per_node = args->async_max_conns_per_node;
	}

	as_policies* p = &cfg.policies;
	p->info.timeout = 10000;

	// Transfer ownership of all heap allocated TLS fields via shallow copy, and
	// forget them here, so that _free_args() doesn't free them too.
	memcpy(&cfg.tls, &args->tls, sizeof(as_config_tls));
	memset(&args->tls, 0, sizeof(as_config_tls));
	cfg.auth_mode = args->auth_mode;

	aerospike_init(client, &cfg);

	// the client has its own copy of the password now
	password_wipe(cfg.password, sizeof(cfg.password));
	password_wipe(args->password, sizeof(args->password));

	as_error err;
	as_status status = aerospike_connect(client, &err);

	// The client reads these only while connecting. Its own copies, the
	// cluster's password hash and, with external authentication, its password,
	// are out of asbench's reach.
	password_wipe(client->config.password, sizeof(client->config.password));

	if (client->config.tls.keyfile_pw != NULL) {
		password_wipe(client->config.tls.keyfile_pw,
				strlen(client->config.tls.keyfile_pw));
	}

	if (status != AEROSPIKE_OK) {
		blog_error("%s\n", err.message);

		// From C client 8.0.0, an async client needs aerospike_close() even
		// after a failed connect, to release its seed provider and address
		// translator. aerospike_destroy() frees the rest of the config only
		// once no event loop is left, so the loops close first.
		as_error close_err;
		aerospike_close(client, &close_err);

		if (loops) {
			as_event_close_loops();
		}

		aerospike_destroy(client);
		return 1;
	}
	return 0;
}

LOCAL_HELPER bool
is_single_bin(aerospike* client, const char* namespace)
{
	char filter[256];
	snprintf(filter, sizeof(filter), "namespace/%s", namespace);
	
	char* res = 0;
	as_error err;
	as_status rc = aerospike_info_any(client, &err, 0, filter, &res);
	bool single_bin = false;
	
	if (rc == AEROSPIKE_OK) {
		static const char* search = "single-bin=";
		char* p = strstr(res, search);
		
		if (p) {
			// The compiler (with -O3 flag) will know search is a literal and
			// optimize strlen accordingly.
			p += strlen(search);
			char* q = strchr(p, ';');
			
			if (q) {
				*q = 0;
				
				if (strcmp(p, "true") == 0) {
					single_bin = true;
				}
			}
		}
		free(res);
	}
	else {
		blog_error("Info request failed: %d - %s\n", err.code, err.message);
	}
	return single_bin;
}

/*
 * Sets the tls name of all hosts which don't have a set tls name.
 */
LOCAL_HELPER void
add_default_tls_host(as_config *as_conf, const char* tls_name)
{
	as_host* host;
	uint32_t num_hosts = as_conf->hosts->capacity;

	for (uint32_t i = 0; i < num_hosts; i++) {
		host = (as_host*) as_vector_get(as_conf->hosts, i);

		if(host->tls_name == NULL) {
			host->tls_name = strdup(tls_name);
		}
	}
}

/*
 * allocates and initializes a new threaddata struct, returning a pointer to it
 */
LOCAL_HELPER tdata_t*
init_tdata(const args_t* args, cdata_t* cdata, thr_coord_t* coord,
		uint32_t t_idx)
{
	tdata_t* tdata = (tdata_t*) cf_malloc(sizeof(tdata_t));

	tdata->cdata = cdata;
	tdata->coord = coord;
	if (args->seed_set) {
		seed_as_random(&tdata->random_state, ~args->seed, t_idx);
	}
	else {
		as_random_init(&tdata->random_state);
	}
	tdata->random = &tdata->random_state;
	tdata->t_idx = t_idx;
	// always start on the first stage
	atomic_init(&tdata->stage_idx, 0);

	atomic_init(&tdata->do_work, true);
	atomic_init(&tdata->finished, false);

	as_policies* p = &tdata->policies;
	as_policies_init(p);

	p->read.base.socket_timeout = args->read_socket_timeout;
	p->read.base.total_timeout = args->read_total_timeout;
	p->read.base.max_retries = args->max_retries;
	p->read.base.sleep_between_retries = args->sleep_between_retries;
	p->read.base.compress = args->enable_compression;
	p->read.key = args->key;
	p->read.replica = args->replica;
	p->read.read_mode_ap = args->read_mode_ap;
	p->read.read_mode_sc = args->read_mode_sc;
	p->read.read_touch_ttl_percent = args->read_touch_ttl_percent;

	p->write.base.socket_timeout = args->write_socket_timeout;
	p->write.base.total_timeout = args->write_total_timeout;
	p->write.base.max_retries = args->max_retries;
	p->write.base.sleep_between_retries = args->sleep_between_retries;
	p->write.base.compress = args->enable_compression;
	p->write.key = args->key;
	p->write.replica = args->replica;
	p->write.commit_level = args->write_commit_level;
	p->write.durable_delete = args->durable_deletes;

	p->apply.base.socket_timeout = args->write_socket_timeout;
	p->apply.base.total_timeout = args->write_total_timeout;
	p->apply.base.max_retries = args->max_retries;
	p->apply.base.sleep_between_retries = args->sleep_between_retries;
	p->apply.base.compress = args->enable_compression;
	p->apply.key = args->key;
	p->apply.replica = args->replica;
	p->apply.commit_level = args->write_commit_level;
	p->apply.durable_delete = args->durable_deletes;

	p->operate.base.socket_timeout = args->write_socket_timeout;
	p->operate.base.total_timeout = args->write_total_timeout;
	p->operate.base.max_retries = args->max_retries;
	p->operate.base.sleep_between_retries = args->sleep_between_retries;
	p->operate.base.compress = args->enable_compression;
	p->operate.key = args->key;
	p->operate.replica = args->replica;
	p->operate.commit_level = args->write_commit_level;
	p->operate.durable_delete = args->durable_deletes;
	p->operate.read_mode_ap = args->read_mode_ap;
	p->operate.read_mode_sc = args->read_mode_sc;
	p->operate.read_touch_ttl_percent = args->read_touch_ttl_percent;

	p->remove.base.socket_timeout = args->write_socket_timeout;
	p->remove.base.total_timeout = args->write_total_timeout;
	p->remove.base.max_retries = args->max_retries;
	p->remove.base.sleep_between_retries = args->sleep_between_retries;
	p->remove.base.compress = args->enable_compression;
	p->remove.key = args->key;
	p->remove.replica = args->replica;
	p->remove.commit_level = args->write_commit_level;
	p->remove.durable_delete = args->durable_deletes;

	// batch writes, and batch deletes of some bins (DB with --write-bins),
	// take these per record from batch_write. Each record's TTL is set in its
	// operations.
	p->batch_write.key = args->key;
	p->batch_write.commit_level = args->write_commit_level;
	p->batch_write.durable_delete = args->durable_deletes;

	// batch record deletes take these per record from batch_remove
	p->batch_remove.key = args->key;
	p->batch_remove.commit_level = args->write_commit_level;
	p->batch_remove.durable_delete = args->durable_deletes;

	p->batch.base.socket_timeout = args->read_socket_timeout;
	p->batch.base.total_timeout = args->read_total_timeout;
	p->batch.base.max_retries = args->max_retries;
	p->batch.base.sleep_between_retries = args->sleep_between_retries;
	p->batch.base.compress = args->enable_compression;
	p->batch.replica = args->replica;
	p->batch.read_mode_ap = args->read_mode_ap;
	p->batch.read_mode_sc = args->read_mode_sc;
	p->batch.read_touch_ttl_percent = args->read_touch_ttl_percent;

	p->info.timeout = 10000;

	return tdata;
}

LOCAL_HELPER void
destroy_tdata(tdata_t* tdata)
{
}

LOCAL_HELPER int
_run(const args_t* args, cdata_t* cdata)
{
	int ret = 0;
	thr_coord_t coord;

	// first figure out how many threads we'll be spawning
	uint32_t n_threads;
	void* (*worker_fn)(void*);

	// output thread + all the worker threads
	n_threads = 1 + cdata->transaction_worker_threads;
	worker_fn = transaction_worker;

	// initialize the list of all thread pointers/data pointers
	tdata_t** tdatas = (tdata_t**) cf_malloc(n_threads * sizeof(tdata_t*));

	for (uint32_t i = 0; i < n_threads; i++) {
		tdatas[i] = init_tdata(args, cdata, &coord, i);
	}

	// pause before the first workload stage (using the logger thread's
	// as_random)
	stage_random_pause(tdatas[n_threads - 1]->random, &cdata->stages.stages[0]);

	// then initialize the thread coordinator struct, before spawning any
	// threads which will be referencing it
	thr_coordinator_init(&coord, n_threads);

	pthread_t* threads = (pthread_t*) cf_malloc(n_threads * sizeof(pthread_t));

	// then initialize periodic output thread
	tdata_t* out_worker_tdata = tdatas[n_threads - 1];
	if (pthread_create(&threads[n_threads - 1], NULL, periodic_output_worker,
				out_worker_tdata) != 0) {
		blog_error("Failed to create output thread\n");
		cf_free(threads);
		cf_free(tdatas);
		thr_coordinator_free(&coord);
		return -1;
	}

	// then create all the worker threads
	blog_info("Start %d transaction threads\n", n_threads - 1);

	uint32_t i;
	// since the output worker threaddata is in slot 0
	for (i = 0; i < n_threads - 1; i++) {
		tdata_t* tdata = tdatas[i];

		if (pthread_create(&threads[i], NULL, worker_fn, tdata) != 0) {
			blog_error("Failed to create transaction worker thread\n");
			ret = -1;

			// go to clean up the rest of the threads that have already
			// been spawned
			break;
		}
	}

	if (ret == 0) {
		struct coordinator_worker_args_s coord_args = {
			.coord = &coord,
			.cdata = cdata,
			.tdatas = tdatas,
			.n_threads = n_threads
		};
		// and now enter the coordinator funtion
		coordinator_worker(&coord_args);
	}

	i--;
	for (;;) {
		if (i >= n_threads) {
			// go back and free the logger thread
			i = n_threads - 1;
		}

		// by this point, if all went well, the coordinator thread should have
		// already closed all of these threads, but in the case that something
		// went wrong before we started the coordinator, we need to tell each
		// of these threads to exit
		if (ret != 0) {
			// make thread exit
			// note that we must update finished before do_work, since we don't
			// want any of the threads to enter the pthread barrier 
			tdatas[i]->finished = true;
			tdatas[i]->do_work = false;
		}
		pthread_join(threads[i], NULL);
		destroy_tdata(tdatas[i]);
		cf_free(tdatas[i]);

		if (i == n_threads - 1) {
			break;
		}
		i--;
	}

	cf_free(threads);
	cf_free(tdatas);
	thr_coordinator_free(&coord);

	return ret;
}

