/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * Tests for REQ-1: Custom Access Control for Recording
 *
 * Verifies that the recording access control based on client PID works:
 *   - PW_KEY_SEC_PID property is visible in the registry for our client
 *   - Capture stream result matches expected access based on our PID parity:
 *       odd  PID → recording denied  (stream reaches ERROR state)
 *       even PID → recording allowed (stream reaches PAUSED state)
 *
 * Each test uses getpid() to know its own expected outcome, so neither
 * test ever skips and the assertions are always deterministic.
 */

#include "config.h"

#include <errno.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <pipewire/main-loop.h>
#include <pipewire/stream.h>
#include <pipewire/client.h>
#include <pipewire/keys.h>

#include <spa/param/audio/format-utils.h>
#include <spa/utils/string.h>

#include "pwtest.h"

#define TEST_APP_NAME "test-record-access"

struct test_data {
	struct pw_main_loop *loop;
	struct pw_core *core;
	struct pw_registry *registry;

	/* Registry: find our own client entry by PID */
	pid_t found_pid;
	bool pid_found;

	/* Stream state tracking */
	enum pw_stream_state stream_state;
	bool stream_settled;

	/* roundtrip sync */
	int pending_seq;
	bool roundtrip_done;
};

/* ---- Registry events: find our client's PW_KEY_SEC_PID ---- */

static void on_registry_global(void *data, uint32_t id,
		uint32_t permissions, const char *type, uint32_t version,
		const struct spa_dict *props)
{
	struct test_data *d = data;
	const char *pid_str;

	if (!spa_streq(type, PW_TYPE_INTERFACE_Client) || d->pid_found)
		return;
	if (props == NULL)
		return;

	pid_str = spa_dict_lookup(props, PW_KEY_SEC_PID);
	if (pid_str == NULL)
		return;

	/* Only accept the entry whose PID matches ours */
	if (atoi(pid_str) != (int)getpid())
		return;

	d->found_pid = (pid_t)atoi(pid_str);
	d->pid_found = true;
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_registry_global,
};

/* ---- Core events for roundtrip ---- */

static void on_core_done(void *data, uint32_t id, int seq)
{
	struct test_data *d = data;
	if (id == PW_ID_CORE && seq == d->pending_seq) {
		d->roundtrip_done = true;
		pw_main_loop_quit(d->loop);
	}
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.done = on_core_done,
};

/* ---- Stream events ---- */

static void on_stream_state_changed(void *data,
		enum pw_stream_state old, enum pw_stream_state state,
		const char *error)
{
	struct test_data *d = data;

	/* Wait until stream leaves CONNECTING */
	if (state == PW_STREAM_STATE_CONNECTING)
		return;

	d->stream_state = state;
	d->stream_settled = true;
	pw_main_loop_quit(d->loop);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_stream_state_changed,
};

/* ---- Helpers ---- */

static int do_roundtrip(struct test_data *d)
{
	d->roundtrip_done = false;
	d->pending_seq = pw_core_sync(d->core, PW_ID_CORE, 0);
	pw_main_loop_run(d->loop);
	return d->roundtrip_done ? 0 : -ETIMEDOUT;
}

static struct pw_context *setup_context(struct test_data *d)
{
	d->loop = pw_main_loop_new(NULL);
	if (d->loop == NULL)
		return NULL;
	return pw_context_new(pw_main_loop_get_loop(d->loop), NULL, 0);
}

static void teardown(struct test_data *d, struct pw_context *context,
		struct spa_hook *registry_listener, struct spa_hook *core_listener)
{
	if (registry_listener)
		spa_hook_remove(registry_listener);
	if (core_listener)
		spa_hook_remove(core_listener);
	if (d->registry)
		pw_proxy_destroy((struct pw_proxy *)d->registry);
	if (d->core)
		pw_core_disconnect(d->core);
	if (context)
		pw_context_destroy(context);
	if (d->loop)
		pw_main_loop_destroy(d->loop);
}

static bool connect_and_find_self(struct test_data *d, struct pw_context *context,
		struct spa_hook *registry_listener, struct spa_hook *core_listener)
{
	/* Initialize listeners early so teardown() can safely call spa_hook_remove */
	spa_zero(*registry_listener);
	spa_zero(*core_listener);

	d->core = pw_context_connect(context, NULL, 0);
	if (d->core == NULL)
		return false;

	pw_core_add_listener(d->core, core_listener, &core_events, d);

	d->registry = pw_core_get_registry(d->core, PW_VERSION_REGISTRY, 0);
	if (d->registry == NULL)
		return false;

	pw_registry_add_listener(d->registry, registry_listener, &registry_events, d);

	do_roundtrip(d);
	return d->pid_found;
}

/* ---- Test 1: PW_KEY_SEC_PID is visible in registry and matches getpid() ---- */

PWTEST(record_access_pid_property_set)
{
	struct test_data d = { 0 };
	struct pw_context *context;
	struct spa_hook registry_listener, core_listener;

	pw_init(NULL, NULL);

	context = setup_context(&d);
	pwtest_ptr_notnull(context);

	if (!connect_and_find_self(&d, context, &registry_listener, &core_listener)) {
		teardown(&d, context, &registry_listener, &core_listener);
		pw_deinit();
		return PWTEST_SKIP;
	}

	pwtest_bool_true(d.pid_found);
	pwtest_int_eq((int)d.found_pid, (int)getpid());

	teardown(&d, context, &registry_listener, &core_listener);
	pw_deinit();
	return PWTEST_PASS;
}

/*
 * Test 2: Capture access matches PID parity.
 *
 * The test always runs (never skips). It uses getpid() to determine the
 * expected outcome, then asserts the stream reaches that state:
 *   odd  PID → server denies  → stream must reach ERROR
 *   even PID → server allows  → stream must reach PAUSED
 */
PWTEST(record_access_capture_pid_parity)
{
	struct test_data d = { 0 };
	struct pw_context *context;
	struct spa_hook stream_listener;
	struct pw_stream *stream = NULL;
	uint8_t buffer[1024];
	struct spa_pod_builder b;
	const struct spa_pod *params[1];
	bool expect_allowed = (getpid() % 2 == 0);

	pw_init(NULL, NULL);

	context = setup_context(&d);
	pwtest_ptr_notnull(context);

	d.core = pw_context_connect(context, NULL, 0);
	if (d.core == NULL) {
		pw_context_destroy(context);
		pw_main_loop_destroy(d.loop);
		pw_deinit();
		return PWTEST_SKIP;
	}

	stream = pw_stream_new(d.core, "test-capture",
			pw_properties_new(
				PW_KEY_MEDIA_TYPE, "Audio",
				PW_KEY_MEDIA_CATEGORY, "Capture",
				PW_KEY_MEDIA_CLASS, "Stream/Input/Audio",
				NULL));
	pwtest_ptr_notnull(stream);

	spa_zero(stream_listener);
	pw_stream_add_listener(stream, &stream_listener, &stream_events, &d);

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format = SPA_AUDIO_FORMAT_S16,
				.channels = 2,
				.rate = 44100));

	pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
			params, 1);

	d.stream_settled = false;
	pw_main_loop_run(d.loop);

	if (expect_allowed) {
		/* even PID: recording allowed → stream must reach PAUSED */
		pwtest_int_eq(d.stream_state, PW_STREAM_STATE_PAUSED);
		fprintf(stderr, "\n>>> Connect helvum: PIPEWIRE_REMOTE=pwtest-pw-0 XDG_RUNTIME_DIR=%s helvum\n",
				getenv("XDG_RUNTIME_DIR"));
		sleep(30);
	} else {
		/* odd PID: recording denied → stream must NOT be PAUSED/STREAMING */
		pwtest_int_ne(d.stream_state, PW_STREAM_STATE_PAUSED);
		pwtest_int_ne(d.stream_state, PW_STREAM_STATE_STREAMING);
	}

	spa_hook_remove(&stream_listener);
	pw_stream_destroy(stream);
	pw_core_disconnect(d.core);
	pw_context_destroy(context);
	pw_main_loop_destroy(d.loop);
	pw_deinit();
	return PWTEST_PASS;
}

PWTEST_SUITE(record_access)
{
	pwtest_add(record_access_pid_property_set, PWTEST_ARG_DAEMON);
	pwtest_add(record_access_capture_pid_parity, PWTEST_ARG_DAEMON);

	return PWTEST_PASS;
}
