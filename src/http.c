#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "http.h"
#include "log.h"
#include "util.h"

#define HEADER_MAX	   ((size_t)64 * 1024)
#define READ_CHUNK	   16384
#define IO_TIMEOUT_SEC	   300
#define MAX_CONNECTIONS	   512
#define ACCEPT_POLL_MS	   250
#define CONTENT_LENGTH_MAX 20

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

struct conn_start {
	struct http_server *server;
	int fd;
};

static const char *
reason_phrase(int status)
{
	switch (status) {
	case 100:
		return "Continue";
	case 200:
		return "OK";
	case 400:
		return "Bad Request";
	case 401:
		return "Unauthorized";
	case 403:
		return "Forbidden";
	case 404:
		return "Not Found";
	case 405:
		return "Method Not Allowed";
	case 408:
		return "Request Timeout";
	case 413:
		return "Content Too Large";
	case 429:
		return "Too Many Requests";
	case 431:
		return "Request Header Fields Too Large";
	case 500:
		return "Internal Server Error";
	case 501:
		return "Not Implemented";
	case 502:
		return "Bad Gateway";
	case 503:
		return "Service Unavailable";
	case 504:
		return "Gateway Timeout";
	case 505:
		return "HTTP Version Not Supported";
	case 529:
		return "Overloaded";
	default:
		return status < 400 ? "OK" : "Error";
	}
}

static int
send_all(int fd, const char *data, size_t len)
{
	size_t off;
	ssize_t n;

	off = 0;
	while (off < len) {
		n = send(fd, data + off, len - off, SEND_FLAGS);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static int
conn_write(struct http_conn *c, const char *data, size_t len)
{
	if (c->broken)
		return -1;
	if (send_all(c->fd, data, len) == -1) {
		c->broken = true;
		return -1;
	}
	return 0;
}

static ssize_t
read_more(struct http_conn *c)
{
	char tmp[READ_CHUNK];
	ssize_t n;

	do {
		n = recv(c->fd, tmp, sizeof(tmp), 0);
	} while (n == -1 && errno == EINTR);
	if (n > 0)
		buf_add(&c->in, tmp, (size_t)n);
	return n;
}

const char *
http_header(const struct http_request *r, const char *name)
{
	size_t i;

	for (i = 0; i < r->nheaders; i++) {
		if (strcasecmp(r->headers[i].name, name) == 0)
			return r->headers[i].value;
	}
	return NULL;
}

static void
request_free(struct http_request *r)
{
	size_t i;

	free(r->method);
	free(r->path);
	free(r->query);
	for (i = 0; i < r->nheaders; i++) {
		free(r->headers[i].name);
		free(r->headers[i].value);
	}
	free(r->headers);
	free(r->body);
	memset(r, 0, sizeof(*r));
}

static bool
is_tchar(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	    (c >= '0' && c <= '9') || strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

/* Contains token as a comma-separated element, ignoring case. */
static bool
list_has_token(const char *list, const char *token)
{
	size_t n;
	const char *p;

	if (list == NULL)
		return false;
	n = strlen(token);
	p = list;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (strncasecmp(p, token, n) == 0 &&
		    (p[n] == '\0' || p[n] == ',' || p[n] == ' ' ||
			p[n] == '\t' || p[n] == ';'))
			return true;
		while (*p != '\0' && *p != ',')
			p++;
	}
	return false;
}

static int
parse_request_line(const char *line, size_t len, struct http_request *r)
{
	const char *sp1, *sp2, *target, *q;
	size_t tlen;

	sp1 = memchr(line, ' ', len);
	if (sp1 == NULL || sp1 == line)
		return 400;
	sp2 = memchr(sp1 + 1, ' ', len - (size_t)(sp1 + 1 - line));
	if (sp2 == NULL || sp2 == sp1 + 1)
		return 400;
	if ((size_t)(line + len - (sp2 + 1)) != 8 ||
	    strncmp(sp2 + 1, "HTTP/1.", 7) != 0)
		return 505;
	if (sp2[8] == '1')
		r->minor_version = 1;
	else if (sp2[8] == '0')
		r->minor_version = 0;
	else
		return 505;
	r->method = xstrndup(line, (size_t)(sp1 - line));
	target = sp1 + 1;
	tlen = (size_t)(sp2 - target);
	if ((q = memchr(target, '?', tlen)) != NULL) {
		r->path = xstrndup(target, (size_t)(q - target));
		r->query = xstrndup(q + 1, tlen - (size_t)(q - target) - 1);
	} else {
		r->path = xstrndup(target, tlen);
	}
	return 0;
}

static int
parse_header_line(const char *line, size_t len, struct http_request *r,
    size_t *cap)
{
	const char *colon, *v, *end;
	size_t i, nlen;

	if (line[0] == ' ' || line[0] == '\t')
		return 400; /* obsolete line folding */
	colon = memchr(line, ':', len);
	if (colon == NULL || colon == line)
		return 400;
	nlen = (size_t)(colon - line);
	for (i = 0; i < nlen; i++) {
		if (!is_tchar(line[i]))
			return 400;
	}
	v = colon + 1;
	end = line + len;
	while (v < end && (*v == ' ' || *v == '\t'))
		v++;
	while (end > v && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	if (r->nheaders == *cap) {
		*cap = *cap == 0 ? 16 : *cap * 2;
		r->headers = xrealloc(r->headers, *cap * sizeof(*r->headers));
	}
	r->headers[r->nheaders].name = xstrndup(line, nlen);
	r->headers[r->nheaders].value = xstrndup(v, (size_t)(end - v));
	r->nheaders++;
	return 0;
}

static int
parse_head(const char *head, size_t len, struct http_request *r)
{
	const char *p, *end, *eol;
	size_t cap;
	int rc;
	bool first;

	p = head;
	end = head + len;
	cap = 0;
	first = true;
	/* RFC 9112: ignore empty lines before the request line. */
	while (end - p >= 2 && p[0] == '\r' && p[1] == '\n')
		p += 2;
	while (p < end) {
		eol = mem_find(p, (size_t)(end - p), "\r\n", 2);
		if (eol == NULL)
			eol = end;
		if (eol == p)
			break;
		if (first)
			rc = parse_request_line(p, (size_t)(eol - p), r);
		else
			rc = parse_header_line(p, (size_t)(eol - p), r, &cap);
		if (rc != 0)
			return rc;
		first = false;
		p = eol + 2;
	}
	return first ? 400 : 0;
}

static int
need_bytes(struct http_conn *c, size_t n)
{
	while (c->in.len < n) {
		if (read_more(c) <= 0)
			return -1;
	}
	return 0;
}

static int
read_chunked(struct http_conn *c, struct http_request *r)
{
	struct buf body = BUF_INIT;
	const char *eol;
	unsigned long long size;
	char *end;

	for (;;) {
		while ((eol = mem_find(buf_str(&c->in), c->in.len, "\r\n",
			    2)) == NULL) {
			if (c->in.len > 1024 || read_more(c) <= 0)
				goto bad;
		}
		size = strtoull(buf_str(&c->in), &end, 16);
		if (end == buf_str(&c->in) ||
		    (*end != ';' && *end != '\r' && *end != ' ' &&
			*end != '\t'))
			goto bad;
		buf_consume(&c->in, (size_t)(eol + 2 - buf_str(&c->in)));
		if (size == 0)
			break;
		if (size > c->max_body || body.len + size > c->max_body) {
			buf_free(&body);
			return 413;
		}
		if (need_bytes(c, (size_t)size + 2) == -1)
			goto bad;
		if (c->in.data[size] != '\r' || c->in.data[size + 1] != '\n')
			goto bad;
		buf_add(&body, c->in.data, (size_t)size);
		buf_consume(&c->in, (size_t)size + 2);
	}
	/* Trailer fields end with an empty line; they are discarded. */
	for (;;) {
		while ((eol = mem_find(buf_str(&c->in), c->in.len, "\r\n",
			    2)) == NULL) {
			if (c->in.len > HEADER_MAX || read_more(c) <= 0)
				goto bad;
		}
		if (eol == buf_str(&c->in)) {
			buf_consume(&c->in, 2);
			break;
		}
		buf_consume(&c->in, (size_t)(eol + 2 - buf_str(&c->in)));
	}
	r->body_len = body.len;
	r->body = buf_detach(&body);
	return 0;
bad:
	buf_free(&body);
	return 400;
}

static int
read_body(struct http_conn *c, struct http_request *r)
{
	const char *te, *cl, *expect;
	unsigned long long n;
	char *end;
	size_t i;

	te = http_header(r, "transfer-encoding");
	cl = http_header(r, "content-length");
	expect = http_header(r, "expect");
	if ((te != NULL || cl != NULL) && r->minor_version >= 1 &&
	    expect != NULL && strcasecmp(expect, "100-continue") == 0)
		conn_write(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
	if (te != NULL) {
		/* Chunked must be the final coding; others are unsupported. */
		if (!list_has_token(te, "chunked") ||
		    strcasecmp(te, "chunked") != 0)
			return list_has_token(te, "chunked") ? 501 : 400;
		return read_chunked(c, r);
	}
	if (cl == NULL) {
		r->body = xstrdup("");
		return 0;
	}
	if (cl[0] == '\0' || strlen(cl) > CONTENT_LENGTH_MAX)
		return 400;
	for (i = 0; cl[i] != '\0'; i++) {
		if (cl[i] < '0' || cl[i] > '9')
			return 400;
	}
	n = strtoull(cl, &end, 10);
	if (n > c->max_body)
		return 413;
	if (need_bytes(c, (size_t)n) == -1)
		return 400;
	r->body = xstrndup(c->in.data != NULL ? c->in.data : "", (size_t)n);
	r->body_len = (size_t)n;
	buf_consume(&c->in, (size_t)n);
	return 0;
}

static void
head_common(struct buf *h, struct http_conn *c, int status,
    const char *content_type, const char *extra)
{
	buf_addf(h, "HTTP/1.1 %d %s\r\n", status, reason_phrase(status));
	buf_adds(h, "Server: apibridge\r\n");
	if (content_type != NULL)
		buf_addf(h, "Content-Type: %s\r\n", content_type);
	buf_addf(h, "Connection: %s\r\n", c->close ? "close" : "keep-alive");
	if (extra != NULL)
		buf_adds(h, extra);
}

int
http_respond(struct http_conn *c, int status, const char *content_type,
    const char *extra_headers, const char *body, size_t len)
{
	struct buf h = BUF_INIT;
	int rc;

	if (c->responded)
		return -1;
	c->responded = true;
	head_common(&h, c, status, content_type, extra_headers);
	buf_addf(&h, "Content-Length: %zu\r\n\r\n", len);
	buf_add(&h, body, len);
	rc = conn_write(c, h.data, h.len);
	buf_free(&h);
	return rc;
}

int
http_respond_json(struct http_conn *c, int status, const char *extra_headers,
    const struct json *body)
{
	struct buf b = BUF_INIT;
	int rc;

	json_dump(body, &b);
	rc = http_respond(c, status, "application/json", extra_headers,
	    buf_str(&b), b.len);
	buf_free(&b);
	return rc;
}

int
http_stream_begin(struct http_conn *c, int status, const char *content_type,
    const char *extra_headers)
{
	struct buf h = BUF_INIT;
	int rc;

	if (c->responded)
		return -1;
	c->responded = true;
	c->streaming = true;
	if (!c->chunked)
		c->close = true;
	head_common(&h, c, status, content_type, extra_headers);
	buf_adds(&h, "Cache-Control: no-cache\r\n");
	buf_adds(&h, "X-Accel-Buffering: no\r\n");
	if (c->chunked)
		buf_adds(&h, "Transfer-Encoding: chunked\r\n");
	buf_adds(&h, "\r\n");
	rc = conn_write(c, h.data, h.len);
	buf_free(&h);
	return rc;
}

int
http_stream_write(struct http_conn *c, const char *data, size_t len)
{
	struct buf chunk = BUF_INIT;
	int rc;

	if (!c->streaming || len == 0)
		return c->broken ? -1 : 0;
	if (!c->chunked)
		return conn_write(c, data, len);
	buf_addf(&chunk, "%zx\r\n", len);
	buf_add(&chunk, data, len);
	buf_adds(&chunk, "\r\n");
	rc = conn_write(c, chunk.data, chunk.len);
	buf_free(&chunk);
	return rc;
}

int
http_stream_end(struct http_conn *c)
{
	int rc;

	if (!c->streaming)
		return 0;
	c->streaming = false;
	rc = 0;
	if (c->chunked)
		rc = conn_write(c, "0\r\n\r\n", 5);
	return rc;
}

static void
simple_error(struct http_conn *c, int status)
{
	char body[128];
	int n;

	c->close = true;
	n = snprintf(body, sizeof(body),
	    "{\"error\":{\"message\":\"%s\",\"type\":\"invalid_request_error\"}}",
	    reason_phrase(status));
	http_respond(c, status, "application/json", NULL, body, (size_t)n);
}

static void
set_socket_options(int fd)
{
	struct timeval tv;
	int one;

	one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	tv.tv_sec = IO_TIMEOUT_SEC;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void
serve_connection(struct http_server *s, int fd)
{
	struct http_conn c;
	struct http_request r;
	const char *conn_hdr, *eoh;
	size_t head_len;
	int rc;

	memset(&c, 0, sizeof(c));
	c.fd = fd;
	c.max_body = s->max_body;
	set_socket_options(fd);
	for (;;) {
		while ((eoh = mem_find(buf_str(&c.in), c.in.len, "\r\n\r\n",
			    4)) == NULL) {
			if (c.in.len > HEADER_MAX) {
				simple_error(&c, 431);
				goto done;
			}
			if (read_more(&c) <= 0)
				goto done;
		}
		head_len = (size_t)(eoh - buf_str(&c.in)) + 4;
		memset(&r, 0, sizeof(r));
		c.responded = false;
		c.streaming = false;
		c.close = false;
		if ((rc = parse_head(buf_str(&c.in), head_len - 2, &r)) != 0) {
			request_free(&r);
			simple_error(&c, rc);
			goto done;
		}
		buf_consume(&c.in, head_len);
		conn_hdr = http_header(&r, "connection");
		r.keep_alive = r.minor_version >= 1 ?
		    !list_has_token(conn_hdr, "close") :
		    list_has_token(conn_hdr, "keep-alive");
		if ((rc = read_body(&c, &r)) != 0) {
			request_free(&r);
			simple_error(&c, rc);
			goto done;
		}
		c.chunked = r.minor_version >= 1;
		c.close = !r.keep_alive;
		s->handler(s->arg, &c, &r);
		if (c.streaming)
			http_stream_end(&c);
		if (!c.responded)
			simple_error(&c, 500);
		request_free(&r);
		if (c.close || c.broken)
			break;
	}
done:
	close(fd);
	buf_free(&c.in);
}

static void *
connection_main(void *arg)
{
	struct conn_start *start = arg;
	struct http_server *s = start->server;

	serve_connection(s, start->fd);
	free(start);
	if (s->thread_exit != NULL)
		s->thread_exit();
	pthread_mutex_lock(&s->lock);
	s->active--;
	pthread_cond_broadcast(&s->idle);
	pthread_mutex_unlock(&s->lock);
	return NULL;
}

int
http_server_init(struct http_server *s, http_handler_fn *handler, void *arg,
    size_t max_body)
{
	memset(s, 0, sizeof(*s));
	if (pthread_mutex_init(&s->lock, NULL) != 0)
		return -1;
	if (pthread_cond_init(&s->idle, NULL) != 0) {
		pthread_mutex_destroy(&s->lock);
		return -1;
	}
	s->handler = handler;
	s->arg = arg;
	s->max_body = max_body;
	s->fd = -1;
	return 0;
}

int
http_server_listen(struct http_server *s, const char *host, const char *port,
    char *err, size_t errlen)
{
	struct addrinfo hints, *res, *ai;
	struct sockaddr_storage ss;
	socklen_t sslen;
	int fd, one, rc;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	if ((rc = getaddrinfo(host, port, &hints, &res)) != 0) {
		snprintf(err, errlen, "%s:%s: %s", host, port,
		    gai_strerror(rc));
		return -1;
	}
	fd = -1;
	for (ai = res; ai != NULL; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd == -1)
			continue;
		one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 &&
		    listen(fd, 128) == 0)
			break;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd == -1) {
		snprintf(err, errlen, "cannot listen on %s:%s: %s", host, port,
		    strerror(errno));
		return -1;
	}
	sslen = sizeof(ss);
	if (getsockname(fd, (struct sockaddr *)&ss, &sslen) == 0) {
		if (ss.ss_family == AF_INET)
			s->port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
		else if (ss.ss_family == AF_INET6)
			s->port = ntohs(
			    ((struct sockaddr_in6 *)&ss)->sin6_port);
	}
	s->fd = fd;
	return 0;
}

void
http_server_run(struct http_server *s)
{
	struct conn_start *start;
	struct pollfd pfd;
	pthread_attr_t attr;
	pthread_t tid;
	int fd;

	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	for (;;) {
		pthread_mutex_lock(&s->lock);
		if (s->stopping) {
			pthread_mutex_unlock(&s->lock);
			break;
		}
		pthread_mutex_unlock(&s->lock);
		pfd.fd = s->fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, ACCEPT_POLL_MS) <= 0)
			continue;
		if ((fd = accept(s->fd, NULL, NULL)) == -1) {
			if (errno != EINTR && errno != EAGAIN &&
			    errno != ECONNABORTED)
				log_warn("accept: %s", strerror(errno));
			continue;
		}
		pthread_mutex_lock(&s->lock);
		if (s->active >= MAX_CONNECTIONS) {
			pthread_mutex_unlock(&s->lock);
			log_warn("too many connections; refusing one");
			close(fd);
			continue;
		}
		s->active++;
		pthread_mutex_unlock(&s->lock);
		start = xmalloc(sizeof(*start));
		start->server = s;
		start->fd = fd;
		if (pthread_create(&tid, &attr, connection_main, start) != 0) {
			log_error("cannot create a connection thread");
			close(fd);
			free(start);
			pthread_mutex_lock(&s->lock);
			s->active--;
			pthread_mutex_unlock(&s->lock);
		}
	}
	pthread_attr_destroy(&attr);
}

void
http_server_shutdown(struct http_server *s)
{
	pthread_mutex_lock(&s->lock);
	s->stopping = true;
	pthread_mutex_unlock(&s->lock);
}

void
http_server_stop(struct http_server *s)
{
	pthread_mutex_lock(&s->lock);
	s->stopping = true;
	while (s->active > 0)
		pthread_cond_wait(&s->idle, &s->lock);
	pthread_mutex_unlock(&s->lock);
}

void
http_server_destroy(struct http_server *s)
{
	if (s->fd != -1)
		close(s->fd);
	s->fd = -1;
	pthread_cond_destroy(&s->idle);
	pthread_mutex_destroy(&s->lock);
}
