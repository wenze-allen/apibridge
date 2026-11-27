/*
 * apibridge: a translating proxy between the OpenAI Responses API and
 * the Anthropic Messages API, in both directions.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "http.h"
#include "log.h"
#include "response_store.h"
#include "server.h"
#include "upstream.h"
#include "util.h"

#define DEFAULT_CONFIG "apibridge.json"

static void
usage(void)
{
	fprintf(stderr, "usage: apibridge [-tv] [-c config] [-l host:port]\n");
	exit(2);
}

static void *
signal_main(void *arg)
{
	struct http_server *srv = arg;
	sigset_t set;
	int sig, count;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	for (count = 0;; count++) {
		if (sigwait(&set, &sig) != 0)
			continue;
		if (count > 0) {
			log_warn("second signal; exiting now");
			_exit(1);
		}
		log_info("signal %d: finishing open requests, then exiting",
		    sig);
		http_server_shutdown(srv);
	}
	return NULL;
}

static void
log_routes(const struct config *cfg)
{
	size_t i;

	for (i = 0; i < cfg->nroutes; i++) {
		const struct route *r = &cfg->routes[i];

		log_info("route %s %s -> %s (%s)%s%s",
		    r->api == API_MESSAGES ? "/v1/messages" : "/v1/responses",
		    r->model, r->backend->name,
		    r->backend->protocol == API_MESSAGES ? "messages" :
							   "responses",
		    r->target != NULL ? " as " : "",
		    r->target != NULL ? r->target : "");
	}
}

int
main(int argc, char *argv[])
{
	struct http_server srv;
	struct config cfg;
	struct app app;
	const char *path, *listen;
	char err[512];
	pthread_t sig_thread;
	sigset_t set;
	bool check_only, verbose;
	int ch;

	path = NULL;
	listen = NULL;
	check_only = false;
	verbose = false;
	while ((ch = getopt(argc, argv, "c:hl:tv")) != -1) {
		switch (ch) {
		case 'c':
			path = optarg;
			break;
		case 'l':
			listen = optarg;
			break;
		case 't':
			check_only = true;
			break;
		case 'v':
			verbose = true;
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();
	if (path == NULL) {
		if (access(DEFAULT_CONFIG, R_OK) != 0) {
			fprintf(stderr, "apibridge: no -c given and %s: %s\n",
			    DEFAULT_CONFIG, strerror(errno));
			return 1;
		}
		path = DEFAULT_CONFIG;
	}
	config_init(&cfg);
	if (config_load(&cfg, path, err, sizeof(err)) == -1) {
		fprintf(stderr, "apibridge: %s\n", err);
		config_free(&cfg);
		return 1;
	}
	if (listen != NULL) {
		struct json *j = json_new_object();

		json_set_str(j, "listen", listen);
		if (config_from_json(&cfg, j, NULL, err, sizeof(err)) == -1) {
			fprintf(stderr, "apibridge: %s\n", err);
			json_free(j);
			config_free(&cfg);
			return 1;
		}
		json_free(j);
	}
	if (cfg.log_level >= 0)
		log_set_level((enum log_level)cfg.log_level);
	if (verbose)
		log_set_level(LOG_LEVEL_DEBUG);
	if (check_only) {
		printf("%s: ok, %zu backends, %zu routes, %zu models\n", path,
		    cfg.nbackends, cfg.nroutes, cfg.nmodels);
		config_free(&cfg);
		return 0;
	}
	signal(SIGPIPE, SIG_IGN);
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	if (upstream_global_init() == -1) {
		fprintf(stderr, "apibridge: cannot initialize libcurl\n");
		config_free(&cfg);
		return 1;
	}
	app.cfg = &cfg;
	app.store = store_new(cfg.store_dir, cfg.store_ttl,
	    cfg.store_max_entries);
	if (http_server_init(&srv, app_handle, &app, cfg.max_body) == -1)
		die("cannot initialize the server");
	srv.thread_exit = upstream_thread_cleanup;
	if (
	    http_server_listen(&srv, cfg.listen_host, cfg.listen_port, err,
		sizeof(err)) == -1) {
		fprintf(stderr, "apibridge: %s\n", err);
		store_free(app.store);
		upstream_global_cleanup();
		config_free(&cfg);
		return 1;
	}
	if (pthread_create(&sig_thread, NULL, signal_main, &srv) != 0)
		die("cannot create the signal thread");
	pthread_detach(sig_thread);
	log_info("listening on %s:%d", cfg.listen_host, srv.port);
	log_routes(&cfg);
	http_server_run(&srv);
	http_server_stop(&srv);
	http_server_destroy(&srv);
	store_free(app.store);
	upstream_global_cleanup();
	config_free(&cfg);
	log_info("stopped");
	return 0;
}
