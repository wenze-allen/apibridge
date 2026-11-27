/* Configuration, the capability table, routing, and usage arithmetic. */
#include <string.h>

#include "check.h"
#include "config.h"
#include "tokens.h"
#include "usage.h"

static struct json *
parse(const char *s)
{
	struct json *j = json_parse(s, strlen(s), NULL, 0);

	CHECK(j != NULL);
	return j;
}

static void
test_nearest_effort(void)
{
	struct model_caps caps;
	struct json *j;
	char err[128];

	caps_defaults(&caps);
	j = parse("{\"effort_levels\":[\"none\",\"low\",\"high\",\"max\"]}");
	CHECK(caps_from_json(&caps, j, err, sizeof(err)) == 0);
	CHECK(caps_nearest_effort(&caps, EFFORT_NONE, false) == EFFORT_NONE);
	CHECK(caps_nearest_effort(&caps, EFFORT_MINIMAL, false) == EFFORT_LOW);
	/* A tie goes to the higher level. */
	CHECK(caps_nearest_effort(&caps, EFFORT_MEDIUM, false) == EFFORT_HIGH);
	CHECK(caps_nearest_effort(&caps, EFFORT_XHIGH, false) == EFFORT_MAX);
	/* Messages backends take low and above. */
	CHECK(caps_nearest_effort(&caps, EFFORT_NONE, true) == EFFORT_LOW);
	json_free(j);
	j = parse("{\"effort_levels\":[\"turbo\"]}");
	CHECK(caps_from_json(&caps, j, err, sizeof(err)) == -1);
	json_free(j);
	j = parse("{\"supports_sampling\":1}");
	CHECK(caps_from_json(&caps, j, err, sizeof(err)) == -1);
	json_free(j);
}

static void
test_config(void)
{
	struct config cfg;
	const struct route *r;
	const struct model_caps *mc;
	struct json *j;
	char err[256];

	config_init(&cfg);
	j = parse(
	    "{\"listen\":\"[::1]:9000\",\"strict\":true,"
	    "\"backends\":{\"oa\":{\"protocol\":\"responses\","
	    "\"base_url\":\"https://x/v1/\",\"api_key\":\"k\"},"
	    "\"an\":{\"protocol\":\"messages\",\"base_url\":\"https://y/v1\","
	    "\"headers\":{\"X-A\":\"b\"}}},"
	    "\"routes\":[{\"api\":\"messages\",\"model\":\"claude-*\","
	    "\"backend\":\"oa\",\"target_model\":\"gpt-9\"},"
	    "{\"api\":\"responses\",\"model\":\"*\",\"backend\":\"an\"}],"
	    "\"models\":{\"gpt-*\":{\"supports_sampling\":true}}}");
	if (!CHECK(config_from_json(&cfg, j, NULL, err, sizeof(err)) == 0))
		fprintf(stderr, "  %s\n", err);
	json_free(j);
	check_str(cfg.listen_host, "::1", "listen host");
	check_str(cfg.listen_port, "9000", "listen port");
	CHECK(cfg.strict);
	check_str(cfg.backends[0].base_url, "https://x/v1", "trailing slash");
	check_str(cfg.backends[1].headers[0], "X-A: b", "extra header");
	CHECK(cfg.backends[1].api_key == NULL);
	r = config_route(&cfg, API_MESSAGES, "claude-opus-5-5");
	CHECK(r != NULL && str_eq(r->target, "gpt-9"));
	CHECK(config_route(&cfg, API_MESSAGES, "gpt-4") == NULL);
	r = config_route(&cfg, API_RESPONSES, "anything");
	CHECK(r != NULL && r->backend->protocol == API_MESSAGES);
	mc = config_caps(&cfg, "gpt-9");
	CHECK(mc->supports_sampling && mc->supports_phase);
	mc = config_caps(&cfg, "other");
	CHECK(!mc->supports_sampling);
	config_free(&cfg);

	config_init(&cfg);
	j = parse("{\"routes\":[{\"api\":\"messages\",\"backend\":\"none\"}]}");
	CHECK(config_from_json(&cfg, j, NULL, err, sizeof(err)) == -1);
	json_free(j);
	config_free(&cfg);
}

static void
check_usage(struct json *got, const char *want)
{
	struct json *w = parse(want);

	check_json("usage", got, w);
	json_free(w);
	json_free(got);
}

static void
test_usage(void)
{
	struct json *u, *acc;

	u = parse("{\"input_tokens\":100,\"input_tokens_details\":"
		  "{\"cached_tokens\":60,\"cache_write_tokens\":10},"
		  "\"output_tokens\":20,\"output_tokens_details\":"
		  "{\"reasoning_tokens\":30}}");
	/* Reasoning tokens are capped at the output count. */
	check_usage(usage_to_messages(u),
	    "{\"input_tokens\":30,\"cache_creation_input_tokens\":10,"
	    "\"cache_read_input_tokens\":60,\"output_tokens\":20,"
	    "\"output_tokens_details\":{\"thinking_tokens\":20}}");
	json_free(u);
	u = parse("{\"input_tokens\":5,\"input_tokens_details\":"
		  "{\"cached_tokens\":9}}");
	check_usage(usage_to_messages(u),
	    "{\"input_tokens\":0,\"cache_read_input_tokens\":9}");
	json_free(u);
	u = parse("{\"input_tokens\":30,\"cache_creation_input_tokens\":10,"
		  "\"cache_read_input_tokens\":60,\"output_tokens\":20,"
		  "\"cache_creation\":{\"ephemeral_5m_input_tokens\":10},"
		  "\"output_tokens_details\":{\"thinking_tokens\":7}}");
	check_usage(usage_to_responses(u),
	    "{\"input_tokens\":100,\"input_tokens_details\":"
	    "{\"cached_tokens\":60,\"cache_write_tokens\":10},"
	    "\"output_tokens\":20,\"output_tokens_details\":"
	    "{\"reasoning_tokens\":7},\"total_tokens\":120}");
	json_free(u);
	/* Missing and null fields are omitted, not zeroed. */
	check_usage(usage_to_responses(json_get(NULL, "x")), "{}");
	u = parse("{\"output_tokens\":null}");
	check_usage(usage_to_messages(u), "{}");
	json_free(u);

	acc = parse("{\"input_tokens\":10,\"output_tokens\":1}");
	u = parse("{\"input_tokens\":null,\"output_tokens\":15}");
	usage_merge(acc, u);
	check_usage(acc, "{\"input_tokens\":10,\"output_tokens\":15}");
	json_free(u);
	acc = parse("{\"input_tokens\":10,\"output_tokens\":1}");
	u = parse("{\"input_tokens\":5,\"output_tokens\":2,\"x\":3}");
	usage_add(acc, u);
	check_usage(acc, "{\"input_tokens\":15,\"output_tokens\":3,\"x\":3}");
	json_free(u);
}

static void
test_token_calibration(void)
{
	long long n;
	int i;

	tokens_reset();
	CHECK(tokens_calibrated("m", 1000) == 1000);
	/* The backend reports 1.5 times the estimate. */
	for (i = 0; i < 20; i++)
		tokens_observe("m", 1000, 1500);
	n = tokens_calibrated("m", 2000);
	CHECK(n >= 2950 && n <= 3050);
	/* Another model is not affected; tiny requests are ignored. */
	CHECK(tokens_calibrated("other", 2000) == 2000);
	tokens_observe("other", 10, 1000);
	CHECK(tokens_calibrated("other", 2000) == 2000);
	/* One wild report is clamped and averaged in, not adopted. */
	tokens_observe("m", 1000, 1000000);
	n = tokens_calibrated("m", 1000);
	CHECK(n > 1500 && n < 2500);
	tokens_reset();
}

int
main(void)
{
	test_nearest_effort();
	test_config();
	test_usage();
	test_token_calibration();
	return check_finish("config_test");
}
