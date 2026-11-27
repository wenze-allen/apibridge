/*
 * Configuration: listening address, backends, model routes, and the
 * model capability table that every conversion decision reads.
 */
#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stddef.h>

#include "json.h"

enum api_kind {
	API_MESSAGES,  /* Anthropic Messages, /v1/messages */
	API_RESPONSES, /* OpenAI Responses, /v1/responses */
};

enum effort {
	EFFORT_NONE,
	EFFORT_MINIMAL,
	EFFORT_LOW,
	EFFORT_MEDIUM,
	EFFORT_HIGH,
	EFFORT_XHIGH,
	EFFORT_MAX,
	EFFORT_COUNT,
};

enum thinking_mode {
	THINKING_ADAPTIVE, /* thinking: {type: adaptive} + effort */
	THINKING_ENABLED,  /* thinking: {type: enabled, budget_tokens} */
	THINKING_NONE,	   /* the model does not think */
};

/*
 * One entry per backend model. The Responses fields apply when the
 * model is reached through a Responses backend (direction 1), the
 * Messages fields when it is reached through a Messages backend
 * (direction 2).
 */
struct model_caps {
	char *match; /* fnmatch(3) pattern on the backend model name */
	long long thinking_budget[EFFORT_COUNT];
	long long default_max_tokens;
	long long auto_compact_threshold;
	long long context_window; /* tokens; 0 when unknown */
	enum thinking_mode thinking_mode;
	bool efforts[EFFORT_COUNT];
	/* Responses backends. */
	bool supports_sampling;
	bool supports_encrypted_reasoning;
	bool supports_cache_breakpoint;
	bool supports_phase;
	bool supports_reasoning;
	bool supports_reasoning_context;
	bool supports_input_tokens;
	bool commentary_as_thinking; /* show commentary as thinking */
	bool phase_at_start;	     /* output_item.added has the final phase */
	/* Messages backends. */
	bool can_disable_thinking;
	bool supports_thinking_display;
	bool supports_forced_tool;
	bool supports_mid_system;
	bool supports_auto_cache;
	bool supports_web_search;
	bool prefix_mismatch_drop_block;
};

struct backend {
	char *name;
	char *base_url; /* includes the version prefix, e.g. .../v1 */
	char *api_key;	/* NULL: forward the client's credential */
	char *anthropic_version;
	char *anthropic_beta;
	char **headers; /* extra "Name: value" lines */
	size_t nheaders;
	long timeout;
	long connect_timeout;
	enum api_kind protocol;
};

struct route {
	char *model;  /* fnmatch(3) pattern on the client's model name */
	char *target; /* backend model; NULL keeps the client's name */
	struct backend *backend;
	enum api_kind api; /* the API the client speaks */
};

struct config {
	char *listen_host;
	char *listen_port;
	char **client_keys;
	size_t nclient_keys;
	char *store_dir;
	struct backend *backends;
	size_t nbackends;
	struct route *routes;
	size_t nroutes;
	struct model_caps *models;
	size_t nmodels;
	struct model_caps defaults;
	long long store_ttl;
	size_t store_max_entries;
	size_t max_body;
	int ping_interval;
	int pause_turn_limit;
	int log_level;
	bool strict;
	bool reject_forced_tool;
};

const char *effort_name(enum effort e);
/* Returns -1 for an unknown name. */
int effort_parse(const char *name);

void caps_defaults(struct model_caps *caps);
/* Overrides the fields present in j. */
int caps_from_json(struct model_caps *caps, const struct json *j, char *err,
    size_t errlen);
void caps_free(struct model_caps *caps);
/*
 * Returns the supported level nearest to want, preferring the higher
 * level on a tie. With messages set, only levels a Messages backend
 * accepts as effort (low and above) are candidates.
 */
enum effort caps_nearest_effort(const struct model_caps *caps, enum effort want,
    bool messages);

void config_init(struct config *cfg);
int config_load(struct config *cfg, const char *path, char *err, size_t errlen);
int config_from_json(struct config *cfg, const struct json *root,
    const char *base_dir, char *err, size_t errlen);
void config_free(struct config *cfg);
const struct route *config_route(const struct config *cfg, enum api_kind api,
    const char *model);
const struct model_caps *config_caps(const struct config *cfg,
    const char *model);

#endif
