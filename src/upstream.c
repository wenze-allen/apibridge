#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "upstream.h"
#include "util.h"

#define ERROR_BODY_MAX ((size_t)4 * 1024 * 1024)

struct transfer {
	const struct upstream_request *req;
	struct upstream_response *resp;
	CURL *curl;
	bool checked_status;
	bool streaming;
};

static CURLSH *share;
static pthread_mutex_t share_locks[CURL_LOCK_DATA_LAST];
static pthread_key_t handle_key;
static bool initialized;

static void
share_lock(CURL *h, curl_lock_data data, curl_lock_access access, void *arg)
{
	(void)h;
	(void)access;
	(void)arg;
	pthread_mutex_lock(&share_locks[data]);
}

static void
share_unlock(CURL *h, curl_lock_data data, void *arg)
{
	(void)h;
	(void)arg;
	pthread_mutex_unlock(&share_locks[data]);
}

static void
handle_destroy(void *h)
{
	curl_easy_cleanup(h);
}

int
upstream_global_init(void)
{
	int i;

	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
		return -1;
	for (i = 0; i < CURL_LOCK_DATA_LAST; i++)
		pthread_mutex_init(&share_locks[i], NULL);
	if ((share = curl_share_init()) == NULL)
		return -1;
	curl_share_setopt(share, CURLSHOPT_LOCKFUNC, share_lock);
	curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, share_unlock);
	/*
	 * libcurl does not support sharing the connection cache between
	 * concurrent threads, so only DNS and TLS sessions are shared.
	 */
	curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
	curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
	if (pthread_key_create(&handle_key, handle_destroy) != 0)
		return -1;
	initialized = true;
	return 0;
}

void
upstream_global_cleanup(void)
{
	int i;

	if (!initialized)
		return;
	upstream_thread_cleanup();
	curl_share_cleanup(share);
	share = NULL;
	for (i = 0; i < CURL_LOCK_DATA_LAST; i++)
		pthread_mutex_destroy(&share_locks[i]);
	curl_global_cleanup();
	initialized = false;
}

void
upstream_thread_cleanup(void)
{
	CURL *h;

	if (!initialized)
		return;
	if ((h = pthread_getspecific(handle_key)) != NULL) {
		curl_easy_cleanup(h);
		pthread_setspecific(handle_key, NULL);
	}
}

static CURL *
thread_handle(void)
{
	CURL *h;

	if ((h = pthread_getspecific(handle_key)) != NULL) {
		curl_easy_reset(h);
		return h;
	}
	if ((h = curl_easy_init()) == NULL)
		return NULL;
	pthread_setspecific(handle_key, h);
	return h;
}

static size_t
write_cb(char *data, size_t size, size_t nmemb, void *arg)
{
	struct transfer *t = arg;
	size_t len = size * nmemb;

	if (!t->checked_status) {
		long code = 0;

		curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &code);
		t->resp->status = code;
		t->checked_status = true;
		t->streaming = t->req->stream && t->req->on_data != NULL &&
		    code >= 200 && code < 300;
	}
	if (t->streaming) {
		if (t->req->on_data(t->req->arg, data, len) != 0) {
			t->resp->aborted = true;
			return 0;
		}
		return len;
	}
	if (t->resp->body.len + len > ERROR_BODY_MAX && t->req->stream)
		return len; /* keep the start of an oversized error body */
	buf_add(&t->resp->body, data, len);
	return len;
}

static int
progress_cb(void *arg, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
    curl_off_t ulnow)
{
	struct transfer *t = arg;

	(void)dltotal;
	(void)dlnow;
	(void)ultotal;
	(void)ulnow;
	if (t->req->on_tick != NULL && t->req->on_tick(t->req->arg) != 0) {
		t->resp->aborted = true;
		return 1;
	}
	return 0;
}

static struct curl_slist *
build_headers(const struct upstream_request *req)
{
	const struct backend *be = req->backend;
	struct curl_slist *h, *next;
	struct buf line = BUF_INIT;
	const char *key, *beta;
	size_t i;

	h = NULL;
#define ADD(s)                                           \
	do {                                             \
		next = curl_slist_append(h, (s));        \
		if (next == NULL)                        \
			die("curl_slist_append failed"); \
		h = next;                                \
	} while (0)
	ADD("Content-Type: application/json");
	ADD(req->stream ? "Accept: text/event-stream" :
			  "Accept: application/json");
	ADD("Expect:");
	ADD("User-Agent: apibridge/0.1");
	key = be->api_key != NULL ? be->api_key : req->client_key;
	if (be->protocol == API_MESSAGES) {
		if (key != NULL) {
			buf_reset(&line);
			buf_addf(&line, "x-api-key: %s", key);
			ADD(buf_str(&line));
		}
		buf_reset(&line);
		buf_addf(&line, "anthropic-version: %s", be->anthropic_version);
		ADD(buf_str(&line));
		beta = be->anthropic_beta != NULL ? be->anthropic_beta :
						    req->anthropic_beta;
		if (beta != NULL) {
			buf_reset(&line);
			buf_addf(&line, "anthropic-beta: %s", beta);
			ADD(buf_str(&line));
		}
	} else if (key != NULL) {
		buf_reset(&line);
		buf_addf(&line, "Authorization: Bearer %s", key);
		ADD(buf_str(&line));
	}
	for (i = 0; i < be->nheaders; i++)
		ADD(be->headers[i]);
#undef ADD
	buf_free(&line);
	return h;
}

void
upstream_post(const struct upstream_request *req,
    struct upstream_response *resp)
{
	struct curl_slist *headers;
	struct transfer t;
	struct buf url = BUF_INIT;
	char errbuf[CURL_ERROR_SIZE];
	CURLcode rc;
	CURL *h;

	memset(resp, 0, sizeof(*resp));
	if ((h = thread_handle()) == NULL) {
		snprintf(resp->error, sizeof(resp->error),
		    "cannot create a curl handle");
		return;
	}
	memset(&t, 0, sizeof(t));
	t.req = req;
	t.resp = resp;
	t.curl = h;
	buf_addf(&url, "%s%s", req->backend->base_url, req->path);
	headers = build_headers(req);
	errbuf[0] = '\0';
	curl_easy_setopt(h, CURLOPT_URL, buf_str(&url));
	curl_easy_setopt(h, CURLOPT_POST, 1L);
	curl_easy_setopt(h, CURLOPT_POSTFIELDS, req->body);
	curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE,
	    (curl_off_t)req->body_len);
	curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
	curl_easy_setopt(h, CURLOPT_WRITEDATA, &t);
	curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, progress_cb);
	curl_easy_setopt(h, CURLOPT_XFERINFODATA, &t);
	curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
	curl_easy_setopt(h, CURLOPT_SHARE, share);
	curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT,
	    req->backend->connect_timeout);
	curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(h, CURLOPT_TCP_NODELAY, 1L);
	if (req->stream) {
		/* A stream may run long; fail only when it stalls. */
		curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
		curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME,
		    req->backend->timeout);
	} else {
		curl_easy_setopt(h, CURLOPT_TIMEOUT, req->backend->timeout);
		curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
	}
	rc = curl_easy_perform(h);
	if (!t.checked_status)
		curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &resp->status);
	if (rc != CURLE_OK && !resp->aborted) {
		snprintf(resp->error, sizeof(resp->error), "%s",
		    errbuf[0] != '\0' ? errbuf : curl_easy_strerror(rc));
		if (!t.streaming)
			resp->status = 0;
		log_warn("backend %s%s: %s", req->backend->base_url, req->path,
		    resp->error);
	}
	curl_easy_setopt(h, CURLOPT_ERRORBUFFER, NULL);
	curl_easy_setopt(h, CURLOPT_HTTPHEADER, NULL);
	curl_slist_free_all(headers);
	buf_free(&url);
}

void
upstream_response_free(struct upstream_response *resp)
{
	buf_free(&resp->body);
}
