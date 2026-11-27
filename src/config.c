#include <errno.h>
#include <fnmatch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "log.h"
#include "util.h"

static const char *const effort_names[EFFORT_COUNT] = { "none", "minimal",
	"low", "medium", "high", "xhigh", "max" };

const char *
effort_name(enum effort e)
{
	if ((int)e < 0 || e >= EFFORT_COUNT)
		return "medium";
	return effort_names[e];
}

int
effort_parse(const char *name)
{
	int i;

	if (name == NULL)
		return -1;
	for (i = 0; i < EFFORT_COUNT; i++) {
		if (strcmp(name, effort_names[i]) == 0)
			return i;
	}
	return -1;
}

void
caps_defaults(struct model_caps *caps)
{
	static const long long budgets[EFFORT_COUNT] = { 0, 1024, 2048, 8192,
		16384, 32768, 65536 };
	int i;

	memset(caps, 0, sizeof(*caps));
	for (i = 0; i < EFFORT_COUNT; i++) {
		caps->efforts[i] = true;
		caps->thinking_budget[i] = budgets[i];
	}
	caps->default_max_tokens = 32000;
	caps->thinking_mode = THINKING_ADAPTIVE;
	caps->supports_encrypted_reasoning = true;
	caps->supports_phase = true;
	caps->supports_reasoning = true;
	caps->can_disable_thinking = true;
	caps->supports_thinking_display = true;
	/* The newest Claude models reject forced tool use. */
	caps->supports_forced_tool = false;
	caps->supports_auto_cache = true;
	caps->supports_web_search = true;
}

void
caps_free(struct model_caps *caps)
{
	free(caps->match);
	caps->match = NULL;
}

static int set_err(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int
set_err(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
	return -1;
}

static int
read_bool(const struct json *j, const char *key, bool *out, char *err,
    size_t errlen)
{
	const struct json *v;

	if ((v = json_get(j, key)) == NULL)
		return 0;
	if (v->type != JSON_BOOL)
		return set_err(err, errlen, "%s: expected a boolean", key);
	*out = v->boolean;
	return 0;
}

static int
read_int(const struct json *j, const char *key, long long *out, char *err,
    size_t errlen)
{
	const struct json *v;

	if ((v = json_get(j, key)) == NULL)
		return 0;
	if (!json_int_value(v, out) || *out < 0)
		return set_err(err, errlen,
		    "%s: expected a non-negative integer", key);
	return 0;
}

int
caps_from_json(struct model_caps *caps, const struct json *j, char *err,
    size_t errlen)
{
	static const struct {
		const char *key;
		size_t off;
	} bools[] = {
		{ "supports_sampling",
		    offsetof(struct model_caps, supports_sampling) },
		{ "supports_encrypted_reasoning",
		    offsetof(struct model_caps, supports_encrypted_reasoning) },
		{ "supports_cache_breakpoint",
		    offsetof(struct model_caps, supports_cache_breakpoint) },
		{ "supports_phase",
		    offsetof(struct model_caps, supports_phase) },
		{ "supports_reasoning",
		    offsetof(struct model_caps, supports_reasoning) },
		{ "supports_reasoning_context",
		    offsetof(struct model_caps, supports_reasoning_context) },
		{ "supports_input_tokens",
		    offsetof(struct model_caps, supports_input_tokens) },
		{ "commentary_as_thinking",
		    offsetof(struct model_caps, commentary_as_thinking) },
		{ "phase_at_start",
		    offsetof(struct model_caps, phase_at_start) },
		{ "can_disable_thinking",
		    offsetof(struct model_caps, can_disable_thinking) },
		{ "supports_thinking_display",
		    offsetof(struct model_caps, supports_thinking_display) },
		{ "supports_forced_tool",
		    offsetof(struct model_caps, supports_forced_tool) },
		{ "supports_mid_system",
		    offsetof(struct model_caps, supports_mid_system) },
		{ "supports_auto_cache",
		    offsetof(struct model_caps, supports_auto_cache) },
		{ "supports_web_search",
		    offsetof(struct model_caps, supports_web_search) },
		{ "prefix_mismatch_drop_block",
		    offsetof(struct model_caps, prefix_mismatch_drop_block) },
	};
	const struct json *v;
	const char *mode;
	size_t i;
	int e;

	if (!json_is(j, JSON_OBJECT))
		return set_err(err, errlen, "%s: expected an object",
		    "model capabilities");
	for (i = 0; i < sizeof(bools) / sizeof(bools[0]); i++) {
		bool *field = (bool *)((char *)caps + bools[i].off);

		if (read_bool(j, bools[i].key, field, err, errlen) == -1)
			return -1;
	}
	if (read_int(j, "default_max_tokens", &caps->default_max_tokens, err,
		errlen) == -1 ||
	    read_int(j, "context_window", &caps->context_window, err, errlen) ==
		-1 ||
	    read_int(j, "auto_compact_threshold", &caps->auto_compact_threshold,
		err, errlen) == -1)
		return -1;
	if ((mode = json_get_str(j, "thinking_mode")) != NULL) {
		if (strcmp(mode, "adaptive") == 0)
			caps->thinking_mode = THINKING_ADAPTIVE;
		else if (strcmp(mode, "enabled") == 0)
			caps->thinking_mode = THINKING_ENABLED;
		else if (strcmp(mode, "none") == 0)
			caps->thinking_mode = THINKING_NONE;
		else
			return set_err(err, errlen,
			    "thinking_mode: unknown mode %s", mode);
	}
	if ((v = json_get(j, "effort_levels")) != NULL) {
		if (v->type != JSON_ARRAY)
			return set_err(err, errlen, "%s: expected an array",
			    "effort_levels");
		memset(caps->efforts, 0, sizeof(caps->efforts));
		for (i = 0; i < v->nkids; i++) {
			if ((e = effort_parse(json_is(v->kids[i], JSON_STRING) ?
				     v->kids[i]->str :
				     NULL)) < 0)
				return set_err(err, errlen,
				    "effort_levels: unknown level %s",
				    json_is(v->kids[i], JSON_STRING) ?
					v->kids[i]->str :
					"(not a string)");
			caps->efforts[e] = true;
		}
	}
	if ((v = json_get(j, "thinking_budgets")) != NULL) {
		if (v->type != JSON_OBJECT)
			return set_err(err, errlen, "%s: expected an object",
			    "thinking_budgets");
		for (i = 0; i < v->nkids; i++) {
			long long n;

			if ((e = effort_parse(v->kids[i]->key)) < 0)
				return set_err(err, errlen,
				    "thinking_budgets: unknown level %s",
				    v->kids[i]->key);
			if (!json_int_value(v->kids[i], &n) || n < 0)
				return set_err(err, errlen,
				    "thinking_budgets.%s: expected an integer",
				    v->kids[i]->key);
			caps->thinking_budget[e] = n;
		}
	}
	return 0;
}

enum effort
caps_nearest_effort(const struct model_caps *caps, enum effort want,
    bool messages)
{
	int lo, best, dist, i;

	lo = messages ? EFFORT_LOW : EFFORT_NONE;
	if ((int)want < lo)
		want = (enum effort)lo;
	best = -1;
	dist = EFFORT_COUNT + 1;
	for (i = lo; i < EFFORT_COUNT; i++) {
		int d;

		if (!caps->efforts[i])
			continue;
		d = i > (int)want ? i - (int)want : (int)want - i;
		if (d < dist || (d == dist && i > best)) {
			best = i;
			dist = d;
		}
	}
	return best < 0 ? want : (enum effort)best;
}

void
config_init(struct config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	caps_defaults(&cfg->defaults);
	cfg->listen_host = xstrdup("127.0.0.1");
	cfg->listen_port = xstrdup("8787");
	cfg->store_ttl = 30LL * 24 * 3600;
	cfg->store_max_entries = 10000;
	cfg->max_body = (size_t)32 * 1024 * 1024;
	cfg->ping_interval = 10;
	cfg->pause_turn_limit = 5;
	cfg->log_level = -1;
}

static void
backend_free(struct backend *b)
{
	size_t i;

	free(b->name);
	free(b->base_url);
	free(b->api_key);
	free(b->anthropic_version);
	free(b->anthropic_beta);
	for (i = 0; i < b->nheaders; i++)
		free(b->headers[i]);
	free((void *)b->headers);
}

void
config_free(struct config *cfg)
{
	size_t i;

	free(cfg->listen_host);
	free(cfg->listen_port);
	for (i = 0; i < cfg->nclient_keys; i++)
		free(cfg->client_keys[i]);
	free((void *)cfg->client_keys);
	free(cfg->store_dir);
	for (i = 0; i < cfg->nbackends; i++)
		backend_free(&cfg->backends[i]);
	free(cfg->backends);
	for (i = 0; i < cfg->nroutes; i++) {
		free(cfg->routes[i].model);
		free(cfg->routes[i].target);
	}
	free(cfg->routes);
	for (i = 0; i < cfg->nmodels; i++)
		caps_free(&cfg->models[i]);
	free(cfg->models);
	caps_free(&cfg->defaults);
	memset(cfg, 0, sizeof(*cfg));
}

static char *
trim_dup(const char *s, size_t len)
{
	while (len > 0 &&
	    (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
		s[len - 1] == '\t'))
		len--;
	while (len > 0 && (*s == ' ' || *s == '\t')) {
		s++;
		len--;
	}
	return xstrndup(s, len);
}

static char *
read_key_file(const char *path, const char *base_dir)
{
	struct buf full = BUF_INIT, data = BUF_INIT;
	FILE *fp;
	char *key;
	int rc;

	if (path[0] != '/' && base_dir != NULL && base_dir[0] != '\0')
		buf_addf(&full, "%s/%s", base_dir, path);
	else
		buf_adds(&full, path);
	if ((fp = fopen(buf_str(&full), "r")) == NULL) {
		log_error("cannot open api_key_file %s: %s", buf_str(&full),
		    strerror(errno));
		buf_free(&full);
		return NULL;
	}
	rc = buf_read_file(&data, fp);
	fclose(fp);
	if (rc == -1) {
		log_error("cannot read api_key_file %s", buf_str(&full));
		buf_free(&full);
		buf_free(&data);
		return NULL;
	}
	buf_free(&full);
	key = trim_dup(buf_str(&data), data.len);
	buf_free(&data);
	return key;
}

static int
parse_listen(struct config *cfg, const char *s, char *err, size_t errlen)
{
	const char *colon;

	if (s[0] == '[') {
		const char *close = strchr(s, ']');

		if (close == NULL || close[1] != ':')
			return set_err(err, errlen, "listen: bad address %s",
			    s);
		free(cfg->listen_host);
		cfg->listen_host = xstrndup(s + 1, (size_t)(close - s - 1));
		free(cfg->listen_port);
		cfg->listen_port = xstrdup(close + 2);
		return 0;
	}
	if ((colon = strrchr(s, ':')) == NULL)
		return set_err(err, errlen,
		    "listen: expected host:port, got %s", s);
	free(cfg->listen_host);
	cfg->listen_host = colon == s ? xstrdup("0.0.0.0") :
					xstrndup(s, (size_t)(colon - s));
	free(cfg->listen_port);
	cfg->listen_port = xstrdup(colon + 1);
	return 0;
}

static int
parse_protocol(const char *s, enum api_kind *out)
{
	if (str_eq(s, "messages") || str_eq(s, "anthropic")) {
		*out = API_MESSAGES;
		return 0;
	}
	if (str_eq(s, "responses") || str_eq(s, "openai")) {
		*out = API_RESPONSES;
		return 0;
	}
	return -1;
}

static int
parse_backend(struct backend *b, const char *name, const struct json *j,
    const char *base_dir, char *err, size_t errlen)
{
	const struct json *headers;
	const char *s;
	long long n;
	size_t i;

	b->name = xstrdup(name);
	b->timeout = 600;
	b->connect_timeout = 30;
	if (!json_is(j, JSON_OBJECT))
		return set_err(err, errlen, "backends.%s: expected an object",
		    name);
	if (parse_protocol(json_get_str(j, "protocol"), &b->protocol) == -1)
		return set_err(err, errlen,
		    "backends.%s.protocol: expected \"messages\" or \"responses\"",
		    name);
	if ((s = json_get_str(j, "base_url")) == NULL)
		return set_err(err, errlen, "backends.%s.base_url: required",
		    name);
	b->base_url = trim_dup(s, strlen(s));
	while (strlen(b->base_url) > 0 &&
	    b->base_url[strlen(b->base_url) - 1] == '/')
		b->base_url[strlen(b->base_url) - 1] = '\0';
	if ((s = json_get_str(j, "api_key")) != NULL) {
		b->api_key = xstrdup(s);
	} else if ((s = json_get_str(j, "api_key_env")) != NULL) {
		const char *v = getenv(s);

		if (v != NULL && v[0] != '\0')
			b->api_key = xstrdup(v);
		else
			log_warn(
			    "backend %s: environment variable %s is not set",
			    name, s);
	} else if ((s = json_get_str(j, "api_key_file")) != NULL) {
		if ((b->api_key = read_key_file(s, base_dir)) == NULL)
			return set_err(err, errlen,
			    "backends.%s.api_key_file: cannot read the file",
			    name);
	}
	s = json_get_str(j, "anthropic_version");
	b->anthropic_version = xstrdup(s != NULL ? s : "2026-10-21");
	if ((s = json_get_str(j, "anthropic_beta")) != NULL)
		b->anthropic_beta = xstrdup(s);
	if ((headers = json_get(j, "headers")) != NULL) {
		if (headers->type != JSON_OBJECT)
			return set_err(err, errlen,
			    "backends.%s.headers: expected an object", name);
		b->headers = (char **)xcalloc(headers->nkids,
		    sizeof(*b->headers));
		for (i = 0; i < headers->nkids; i++) {
			struct buf line = BUF_INIT;

			if (!json_is(headers->kids[i], JSON_STRING))
				return set_err(err, errlen,
				    "backends.%s.headers: values must be strings",
				    name);
			buf_addf(&line, "%s: %s", headers->kids[i]->key,
			    headers->kids[i]->str);
			b->headers[b->nheaders++] = buf_detach(&line);
		}
	}
	if (json_get_int(j, "timeout_seconds", &n) && n > 0)
		b->timeout = (long)n;
	if (json_get_int(j, "connect_timeout_seconds", &n) && n > 0)
		b->connect_timeout = (long)n;
	return 0;
}

static struct backend *
find_backend(struct config *cfg, const char *name)
{
	size_t i;

	for (i = 0; i < cfg->nbackends; i++) {
		if (str_eq(cfg->backends[i].name, name))
			return &cfg->backends[i];
	}
	return NULL;
}

static int
parse_routes(struct config *cfg, const struct json *routes, char *err,
    size_t errlen)
{
	size_t i;

	if (!json_is(routes, JSON_ARRAY))
		return set_err(err, errlen, "%s: expected an array", "routes");
	cfg->routes = xcalloc(routes->nkids, sizeof(*cfg->routes));
	for (i = 0; i < routes->nkids; i++) {
		const struct json *r = routes->kids[i];
		struct route *rt = &cfg->routes[cfg->nroutes];
		const char *model, *backend, *target;

		if (parse_protocol(json_get_str(r, "api"), &rt->api) == -1)
			return set_err(err, errlen, "%s",
			    "routes[].api: expected \"messages\" or \"responses\"");
		model = json_get_str(r, "model");
		backend = json_get_str(r, "backend");
		if (backend == NULL ||
		    (rt->backend = find_backend(cfg, backend)) == NULL)
			return set_err(err, errlen,
			    "routes[].backend: unknown backend %s",
			    backend != NULL ? backend : "(missing)");
		rt->model = xstrdup(model != NULL ? model : "*");
		if ((target = json_get_str(r, "target_model")) != NULL)
			rt->target = xstrdup(target);
		cfg->nroutes++;
	}
	return 0;
}

static int
parse_store(struct config *cfg, const struct json *st, char *err, size_t errlen)
{
	const char *dir;
	long long n;

	if (!json_is(st, JSON_OBJECT))
		return set_err(err, errlen, "%s: expected an object", "store");
	if (json_get_int(st, "ttl_seconds", &n) && n > 0)
		cfg->store_ttl = n;
	if (json_get_int(st, "max_entries", &n) && n > 0)
		cfg->store_max_entries = (size_t)n;
	if ((dir = json_get_str(st, "dir")) != NULL)
		cfg->store_dir = xstrdup(dir);
	return 0;
}

int
config_from_json(struct config *cfg, const struct json *root,
    const char *base_dir, char *err, size_t errlen)
{
	const struct json *v;
	const char *s;
	long long n;
	size_t i;

	if (!json_is(root, JSON_OBJECT))
		return set_err(err, errlen, "%s", "config: expected an object");
	if ((s = json_get_str(root, "listen")) != NULL &&
	    parse_listen(cfg, s, err, errlen) == -1)
		return -1;
	cfg->strict = json_get_bool(root, "strict", cfg->strict);
	cfg->reject_forced_tool = json_get_bool(root, "reject_forced_tool",
	    cfg->reject_forced_tool);
	if ((s = json_get_str(root, "log_level")) != NULL &&
	    (cfg->log_level = log_level_parse(s)) < 0)
		return set_err(err, errlen, "log_level: unknown level %s", s);
	if (json_get_int(root, "max_body_bytes", &n) && n > 0)
		cfg->max_body = (size_t)n;
	if (json_get_int(root, "ping_interval_seconds", &n) && n >= 0)
		cfg->ping_interval = (int)(n > 3600 ? 3600 : n);
	if (json_get_int(root, "pause_turn_limit", &n) && n >= 0)
		cfg->pause_turn_limit = (int)(n > 100 ? 100 : n);
	if ((v = json_get(root, "client_api_keys")) != NULL) {
		if (v->type != JSON_ARRAY)
			return set_err(err, errlen, "%s: expected an array",
			    "client_api_keys");
		cfg->client_keys = (char **)xcalloc(v->nkids,
		    sizeof(*cfg->client_keys));
		for (i = 0; i < v->nkids; i++) {
			if (json_is(v->kids[i], JSON_STRING))
				cfg->client_keys[cfg->nclient_keys++] = xstrdup(
				    v->kids[i]->str);
		}
	}
	if ((v = json_get(root, "store")) != NULL &&
	    parse_store(cfg, v, err, errlen) == -1)
		return -1;
	if ((v = json_get(root, "model_defaults")) != NULL &&
	    caps_from_json(&cfg->defaults, v, err, errlen) == -1)
		return -1;
	if ((v = json_get(root, "backends")) != NULL) {
		if (v->type != JSON_OBJECT)
			return set_err(err, errlen, "%s: expected an object",
			    "backends");
		cfg->backends = xcalloc(v->nkids, sizeof(*cfg->backends));
		for (i = 0; i < v->nkids; i++) {
			cfg->nbackends++;
			if (parse_backend(&cfg->backends[i], v->kids[i]->key,
				v->kids[i], base_dir, err, errlen) == -1)
				return -1;
		}
	}
	if ((v = json_get(root, "routes")) != NULL &&
	    parse_routes(cfg, v, err, errlen) == -1)
		return -1;
	if ((v = json_get(root, "models")) != NULL) {
		if (v->type != JSON_OBJECT)
			return set_err(err, errlen, "%s: expected an object",
			    "models");
		cfg->models = xcalloc(v->nkids, sizeof(*cfg->models));
		for (i = 0; i < v->nkids; i++) {
			struct model_caps *mc = &cfg->models[i];

			*mc = cfg->defaults;
			mc->match = xstrdup(v->kids[i]->key);
			cfg->nmodels++;
			if (caps_from_json(mc, v->kids[i], err, errlen) == -1)
				return -1;
		}
	}
	return 0;
}

int
config_load(struct config *cfg, const char *path, char *err, size_t errlen)
{
	struct buf text = BUF_INIT;
	char perr[128], *dir, *slash;
	struct json *root;
	FILE *fp;
	int rc;

	if ((fp = fopen(path, "r")) == NULL) {
		snprintf(err, errlen, "%s: %s", path, strerror(errno));
		return -1;
	}
	rc = buf_read_file(&text, fp);
	fclose(fp);
	if (rc == -1) {
		snprintf(err, errlen, "%s: read error", path);
		buf_free(&text);
		return -1;
	}
	root = json_parse(buf_str(&text), text.len, perr, sizeof(perr));
	buf_free(&text);
	if (root == NULL) {
		snprintf(err, errlen, "%s: %s", path, perr);
		return -1;
	}
	dir = xstrdup(path);
	if ((slash = strrchr(dir, '/')) != NULL)
		*slash = '\0';
	else
		dir[0] = '\0';
	rc = config_from_json(cfg, root, dir, err, errlen);
	free(dir);
	json_free(root);
	return rc;
}

const struct route *
config_route(const struct config *cfg, enum api_kind api, const char *model)
{
	size_t i;

	for (i = 0; i < cfg->nroutes; i++) {
		const struct route *r = &cfg->routes[i];

		if (r->api == api && fnmatch(r->model, model, 0) == 0)
			return r;
	}
	return NULL;
}

const struct model_caps *
config_caps(const struct config *cfg, const char *model)
{
	size_t i;

	for (i = 0; i < cfg->nmodels; i++) {
		if (fnmatch(cfg->models[i].match, model, 0) == 0)
			return &cfg->models[i];
	}
	return &cfg->defaults;
}
