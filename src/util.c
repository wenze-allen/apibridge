#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

static pthread_mutex_t id_lock = PTHREAD_MUTEX_INITIALIZER;
static bool id_deterministic;
static unsigned long long id_counter;

void *
xmalloc(size_t len)
{
	void *p;

	if ((p = malloc(len == 0 ? 1 : len)) == NULL)
		die("out of memory");
	return p;
}

void *
xcalloc(size_t nmemb, size_t len)
{
	void *p;

	if ((p = calloc(nmemb == 0 ? 1 : nmemb, len == 0 ? 1 : len)) == NULL)
		die("out of memory");
	return p;
}

void *
xrealloc(void *ptr, size_t len)
{
	void *p;

	if ((p = realloc(ptr, len == 0 ? 1 : len)) == NULL)
		die("out of memory");
	return p;
}

char *
xstrdup(const char *s)
{
	return xstrndup(s, strlen(s));
}

char *
xstrndup(const char *s, size_t len)
{
	char *p;

	p = xmalloc(len + 1);
	memcpy(p, s, len);
	p[len] = '\0';
	return p;
}

void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("apibridge: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	abort();
}

bool
str_eq(const char *a, const char *b)
{
	if (a == NULL || b == NULL)
		return a == b;
	return strcmp(a, b) == 0;
}

bool
str_has_prefix(const char *s, const char *prefix)
{
	if (s == NULL)
		return false;
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

const char *
mem_find(const char *hay, size_t len, const char *needle, size_t needle_len)
{
	size_t i;

	if (needle_len == 0)
		return hay;
	if (needle_len > len)
		return NULL;
	for (i = 0; i + needle_len <= len; i++) {
		if (hay[i] == needle[0] &&
		    memcmp(hay + i, needle, needle_len) == 0)
			return hay + i;
	}
	return NULL;
}

size_t
utf8_seq_len(const unsigned char *s, size_t avail)
{
	unsigned char c;

	if (avail == 0)
		return 0;
	c = s[0];
	if (c < 0x80)
		return 1;
	if (c >= 0xc2 && c <= 0xdf) {
		if (avail < 2 || (s[1] & 0xc0) != 0x80)
			return 0;
		return 2;
	}
	if (c >= 0xe0 && c <= 0xef) {
		if (avail < 3 || (s[1] & 0xc0) != 0x80 || (s[2] & 0xc0) != 0x80)
			return 0;
		if (c == 0xe0 && s[1] < 0xa0)
			return 0;
		if (c == 0xed && s[1] > 0x9f)
			return 0;
		return 3;
	}
	if (c >= 0xf0 && c <= 0xf4) {
		if (avail < 4 || (s[1] & 0xc0) != 0x80 ||
		    (s[2] & 0xc0) != 0x80 || (s[3] & 0xc0) != 0x80)
			return 0;
		if (c == 0xf0 && s[1] < 0x90)
			return 0;
		if (c == 0xf4 && s[1] > 0x8f)
			return 0;
		return 4;
	}
	return 0;
}

size_t
utf8_encode(uint32_t cp, char out[4])
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xc0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3f));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xe0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[2] = (char)(0x80 | (cp & 0x3f));
		return 3;
	}
	out[0] = (char)(0xf0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
	out[3] = (char)(0x80 | (cp & 0x3f));
	return 4;
}

size_t
utf8_count(const char *s, size_t len)
{
	size_t i, n;

	n = 0;
	for (i = 0; i < len; i++) {
		if (((unsigned char)s[i] & 0xc0) != 0x80)
			n++;
	}
	return n;
}

size_t
utf8_floor(const char *s, size_t len)
{
	size_t i, start;

	if (len == 0)
		return 0;
	/* Find the start of the last character and check it is whole. */
	start = len - 1;
	for (i = 0;
	    i < 3 && start > 0 && ((unsigned char)s[start] & 0xc0) == 0x80; i++)
		start--;
	if (utf8_seq_len((const unsigned char *)s + start, len - start) ==
	    len - start)
		return len;
	return start;
}

static int
urandom_fill(unsigned char *buf, size_t len)
{
	ssize_t n;
	size_t off;
	int fd;

	if ((fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC)) == -1)
		return -1;
	off = 0;
	while (off < len) {
		n = read(fd, buf + off, len - off);
		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0) {
			close(fd);
			return -1;
		}
		off += (size_t)n;
	}
	close(fd);
	return 0;
}

void
random_hex(char *out, size_t nbytes)
{
	static const char digits[] = "0123456789abcdef";
	unsigned char raw[64];
	unsigned long long v;
	size_t i;

	if (nbytes > sizeof(raw))
		die("random_hex: %zu bytes requested", nbytes);
	pthread_mutex_lock(&id_lock);
	if (id_deterministic) {
		v = ++id_counter;
		pthread_mutex_unlock(&id_lock);
		for (i = nbytes; i > 0; i--) {
			raw[i - 1] = (unsigned char)(v & 0xff);
			v >>= 8;
		}
	} else {
		pthread_mutex_unlock(&id_lock);
		if (urandom_fill(raw, nbytes) == -1)
			die("cannot read /dev/urandom");
	}
	for (i = 0; i < nbytes; i++) {
		out[2 * i] = digits[raw[i] >> 4];
		out[2 * i + 1] = digits[raw[i] & 0xf];
	}
	out[2 * nbytes] = '\0';
}

void
id_set_deterministic(void)
{
	pthread_mutex_lock(&id_lock);
	id_deterministic = true;
	id_counter = 0;
	pthread_mutex_unlock(&id_lock);
}

char *
id_new(const char *prefix)
{
	char hex[25];
	size_t plen;
	char *id;

	random_hex(hex, 12);
	plen = strlen(prefix);
	id = xmalloc(plen + sizeof(hex));
	memcpy(id, prefix, plen);
	memcpy(id + plen, hex, sizeof(hex));
	return id;
}

long long
unix_time(void)
{
	return (long long)time(NULL);
}

long long
mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
