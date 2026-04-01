/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * Tests for role-based audio ducking (REQ-1 + REQ-2).
 *
 * REQ-1: basic duck/unduck state machine, volume ramping, reject rules
 * REQ-2: handle-based API, multi-handle concurrency rules
 *
 * Tests run in-process (no PWTEST_ARG_DAEMON) so they call the module C API
 * directly after loading the module.
 */

#include "config.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>

#include <pipewire/pipewire.h>
#include <pipewire/main-loop.h>
#include <pipewire/keys.h>
#include <pipewire/impl.h>
#include <pipewire/private.h>

#include <spa/param/props.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/node/node.h>
#include <spa/node/utils.h>
#include <spa/utils/string.h>
#include <spa/utils/defs.h>

#include "pwtest.h"

/* ------------------------------------------------------------------ */
/* Public API from module-role-ducking (declared here, defined in the module) */

struct pw_duck_manager;
struct pw_duck_handle;

enum pw_duck_state {
	PW_DUCK_STATE_UNDUCKED = 0,
	PW_DUCK_STATE_DUCKING,
	PW_DUCK_STATE_DUCKED,
	PW_DUCK_STATE_UNDUCKING,
};

/* Module → manager */
SPA_EXPORT struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module);

/* System-level state query (per role) */
SPA_EXPORT enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr,
		const char *target_role);

/* Handle lifecycle (REQ-2-1) */
SPA_EXPORT struct pw_duck_handle *pw_duck_manager_create_handle(struct pw_duck_manager *mgr);
SPA_EXPORT void pw_duck_handle_destroy(struct pw_duck_handle *handle);

/* Handle duck / unduck (REQ-2) */
SPA_EXPORT int pw_duck_handle_duck(struct pw_duck_handle *handle,
		const char *target_role, float level, uint32_t duration_ms);
SPA_EXPORT int pw_duck_handle_unduck(struct pw_duck_handle *handle,
		const char *target_role, uint32_t duration_ms);

/* Handle-level state query */
SPA_EXPORT enum pw_duck_state pw_duck_handle_get_state(struct pw_duck_handle *handle,
		const char *target_role);

/* ------------------------------------------------------------------ */
/* Minimal test SPA node */

#define TEST_MAX_CHANNELS 64

struct test_node_ud {
	struct spa_node   iface;
	struct spa_hook_list hooks;

	float     volume;                      /* scalar SPA_PROP_volume */
	float     volumes[TEST_MAX_CHANNELS];  /* SPA_PROP_channelVolumes (kept for compat) */
	uint32_t  n_channels;
};

static int tnode_add_listener(void *object,
		struct spa_hook *listener,
		const struct spa_node_events *events,
		void *data)
{
	struct test_node_ud *ud = object;
	struct spa_param_info params[] = {
		SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_READWRITE),
	};
	struct spa_node_info ninfo = SPA_NODE_INFO_INIT();

	spa_hook_list_append(&ud->hooks, listener, events, data);

	ninfo.change_mask = SPA_NODE_CHANGE_MASK_PARAMS;
	ninfo.n_params    = SPA_N_ELEMENTS(params);
	ninfo.params      = params;
	spa_node_emit_info(&ud->hooks, &ninfo);

	return 0;
}

static int tnode_enum_params(void *object, int seq, uint32_t id,
		uint32_t start, uint32_t num, const struct spa_pod *filter)
{
	struct test_node_ud *ud = object;
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[1];
	struct spa_result_node_params result = {
		.id = id, .index = 0, .next = 1,
	};

	(void)filter; (void)num;

	if (id != SPA_PARAM_Props)
		return -ENOENT;
	if (start >= 1)
		return 0;

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b, SPA_PROP_volume, SPA_POD_Float(ud->volume), 0);
	if (ud->n_channels > 0)
		spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
				SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
						ud->n_channels, ud->volumes), 0);
	result.param = spa_pod_builder_pop(&b, &f[0]);

	spa_node_emit_result(&ud->hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
	return 0;
}

static int tnode_set_param(void *object, uint32_t id, uint32_t flags,
		const struct spa_pod *param)
{
	struct test_node_ud *ud = object;
	struct spa_pod_object *obj = (struct spa_pod_object *)param;
	struct spa_pod_prop *prop;

	(void)flags;

	if (id != SPA_PARAM_Props)
		return -ENOENT;

	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if (prop->key == SPA_PROP_volume) {
			spa_pod_get_float(&prop->value, &ud->volume);
		}
		else if (prop->key == SPA_PROP_channelVolumes) {
			ud->n_channels = spa_pod_copy_array(&prop->value, SPA_TYPE_Float,
					ud->volumes, TEST_MAX_CHANNELS);
		}
	}
	return 0;
}

static const struct spa_node_methods tnode_methods = {
	SPA_VERSION_NODE_METHODS,
	.add_listener = tnode_add_listener,
	.enum_params  = tnode_enum_params,
	.set_param    = tnode_set_param,
};

/* ------------------------------------------------------------------ */
/* Test harness */

struct test_data {
	struct pw_main_loop    *loop;
	struct pw_context      *context;
	struct pw_impl_module  *duck_module;
	struct pw_duck_manager *mgr;
};

#define FLOAT_EPSILON 1e-5f

static bool float_eq(float a, float b)
{
	return fabsf(a - b) < FLOAT_EPSILON;
}

static int setup(struct test_data *d)
{
	pw_init(NULL, NULL);

	d->loop = pw_main_loop_new(NULL);
	if (!d->loop)
		return -errno;

	d->context = pw_context_new(pw_main_loop_get_loop(d->loop), NULL, 0);
	if (!d->context)
		return -errno;

	d->duck_module = pw_context_load_module(d->context,
			"libpipewire-module-role-ducking", NULL, NULL);
	if (!d->duck_module) {
		fprintf(stderr, "failed to load module-role-ducking\n");
		return -ENOENT;
	}

	d->mgr = pw_duck_manager_from_module(d->duck_module);
	if (!d->mgr)
		return -EINVAL;

	return 0;
}

static void teardown(struct test_data *d)
{
	if (d->duck_module)
		pw_impl_module_destroy(d->duck_module);
	if (d->context)
		pw_context_destroy(d->context);
	if (d->loop)
		pw_main_loop_destroy(d->loop);
	pw_deinit();
}

static struct pw_impl_node *create_test_node(struct test_data *d,
		const char *role,
		float *init_volumes, uint32_t n_channels,
		struct test_node_ud **ud_out)
{
	struct pw_impl_node *node;
	struct pw_properties *props;
	struct test_node_ud *ud;
	char buf[1024];
	struct spa_pod_builder b;
	struct spa_pod_frame f[1];

	props = pw_properties_new(
			PW_KEY_MEDIA_CLASS, "Stream/Output/Audio",
			PW_KEY_MEDIA_ROLE, role,
			NULL);
	if (!props)
		return NULL;

	node = pw_context_create_node(d->context, props,
			sizeof(struct test_node_ud));
	if (!node)
		return NULL;

	ud = pw_impl_node_get_user_data(node);
	memset(ud, 0, sizeof(*ud));
	spa_hook_list_init(&ud->hooks);
	ud->volume     = 1.0f;
	ud->n_channels = n_channels;
	if (n_channels > 0)
		memcpy(ud->volumes, init_volumes, n_channels * sizeof(float));

	ud->iface.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE,
			&tnode_methods, ud);

	pw_impl_node_set_implementation(node, &ud->iface);

	if (n_channels > 0) {
		spa_pod_builder_init(&b, buf, sizeof(buf));
		spa_pod_builder_push_object(&b, &f[0],
				SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
				SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
						n_channels, init_volumes), 0);
		pw_impl_node_set_param(node, SPA_PARAM_Props, 0,
				spa_pod_builder_pop(&b, &f[0]));
	}

	pw_impl_node_register(node, NULL);

	if (ud_out)
		*ud_out = ud;

	return node;
}

/* ================================================================
 * REQ-1 Tests (single-handle variants)
 * ================================================================ */

PWTEST(role_ducking_module_loads)
{
	struct test_data d = { 0 };

	pwtest_int_eq(setup(&d), 0);
	pwtest_ptr_notnull(d.mgr);

	teardown(&d);
	return PWTEST_PASS;
}

PWTEST(role_ducking_initial_state_unducked)
{
	struct test_data d = { 0 };

	pwtest_int_eq(setup(&d), 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	teardown(&d);
	return PWTEST_PASS;
}

/* duck() with duration=0 immediately reduces target volume */
PWTEST(role_ducking_duck_reduces_volume)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 0.8f, 0.6f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 2, &ud);
	pwtest_ptr_notnull(node);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* unduck() with duration=0 restores original volume */
PWTEST(role_ducking_unduck_restores_volume)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 0.8f, 0.6f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 2, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_duck_handle_unduck(h, "Music", 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	pwtest_bool_true(float_eq(ud->volume, 1.0f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* duck() while already DUCKING on same handle → -EBUSY (REQ-1 + REQ-2-2) */
PWTEST(role_ducking_ducking_in_progress_rejects)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 2000);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKING);

	/* Same handle, second duck → EBUSY */
	res = pw_duck_handle_duck(h, "Music", 0.1f, 0);
	pwtest_int_eq(res, -EBUSY);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKING);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* While DUCKED, duck() with lower level (more aggressive) → accepted */
PWTEST(role_ducking_ducked_lower_level_accepted)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.5f, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKED);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKED);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* While DUCKED, duck() with same or higher level → -EBUSY */
PWTEST(role_ducking_ducked_higher_level_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKED);

	res = pw_duck_handle_duck(h, "Music", 0.5f, 0);
	pwtest_int_eq(res, -EBUSY);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* While UNDUCKING, more-aggressive duck() → accepted */
PWTEST(role_ducking_unducking_lower_level_accepted)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pw_duck_handle_unduck(h, "Music", 3000);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_UNDUCKING);

	res = pw_duck_handle_duck(h, "Music", 0.1f, 0);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* While UNDUCKING, less-aggressive duck() → -EBUSY */
PWTEST(role_ducking_unducking_higher_level_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pw_duck_handle_unduck(h, "Music", 3000);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_UNDUCKING);

	res = pw_duck_handle_duck(h, "Music", 0.5f, 0);
	pwtest_int_eq(res, -EBUSY);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_UNDUCKING);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Full state cycle with duration=0: UNDUCKED → DUCKED → UNDUCKED */
PWTEST(role_ducking_state_transitions_immediate)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);
	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);
	pw_duck_handle_unduck(h, "Music", 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Full state cycle with duration>0: DUCKING → DUCKED → UNDUCKING → UNDUCKED */
PWTEST(role_ducking_state_transitions_timed)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };
	int res, iters;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 50);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0;
	     iters < 50 && pw_duck_manager_get_state(d.mgr, "Music") == PW_DUCK_STATE_DUCKING;
	     iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	res = pw_duck_handle_unduck(h, "Music", 50);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKING);

	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0;
	     iters < 50 && pw_duck_manager_get_state(d.mgr, "Music") == PW_DUCK_STATE_UNDUCKING;
	     iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Node without volume params is skipped gracefully */
PWTEST(role_ducking_no_volume_no_crash)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float dummy = 0.0f;
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", &dummy, 0, NULL);
	pwtest_ptr_notnull(node);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(res, 0);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Late-registered node gets current duck level immediately */
PWTEST(role_ducking_late_target_gets_current_level)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 1.0f, 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	node = create_test_node(&d, "Music", init_vols, 2, &ud);
	pwtest_ptr_notnull(node);

	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Independent roles do not interfere */
PWTEST(role_ducking_independent_roles)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *music_node, *game_node;
	struct test_node_ud *music_ud, *game_ud;
	float music_vols[1] = { 1.0f };
	float game_vols[1]  = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	music_node = create_test_node(&d, "Music", music_vols, 1, &music_ud);
	game_node  = create_test_node(&d, "Game",  game_vols,  1, &game_ud);
	pwtest_ptr_notnull(music_node);
	pwtest_ptr_notnull(game_node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);

	pwtest_bool_true(float_eq(music_ud->volume, 0.2f));
	pwtest_bool_true(float_eq(game_ud->volume,  1.0f));

	pw_impl_node_destroy(music_node);
	pw_impl_node_destroy(game_node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Invalid arguments are rejected */
PWTEST(role_ducking_invalid_args_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	res = pw_duck_handle_duck(h, "Music", -0.1f, 0);
	pwtest_int_eq(res, -EINVAL);

	res = pw_duck_handle_duck(h, "Music", 1.1f, 0);
	pwtest_int_eq(res, -EINVAL);

	res = pw_duck_handle_duck(h, "Music", 0.2f, 5001);
	pwtest_int_eq(res, -EINVAL);

	res = pw_duck_handle_unduck(h, "Music", 5001);
	pwtest_int_eq(res, -EINVAL);

	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * REQ-2 Tests: handle lifecycle and multi-handle concurrency
 * ================================================================ */

/* REQ-2-1: handle create/destroy */
PWTEST(role_ducking_handle_create_destroy)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h1, *h2;

	pwtest_int_eq(setup(&d), 0);

	h1 = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h1);

	h2 = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h2);
	pwtest_ptr_ne(h1, h2);

	/* Initial state per handle is UNDUCKED */
	pwtest_int_eq(pw_duck_handle_get_state(h1, "Music"), PW_DUCK_STATE_UNDUCKED);
	pwtest_int_eq(pw_duck_handle_get_state(h2, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_duck_handle_destroy(h1);
	pw_duck_handle_destroy(h2);
	teardown(&d);
	return PWTEST_PASS;
}

/* REQ-2-2: same handle, request while in progress → -EBUSY */
PWTEST(role_ducking_handle_busy_rejects)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	/* Start long duck → DUCKING */
	res = pw_duck_handle_duck(h, "Music", 0.3f, 2000);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKING);

	/* duck again on same handle while DUCKING → -EBUSY */
	res = pw_duck_handle_duck(h, "Music", 0.1f, 0);
	pwtest_int_eq(res, -EBUSY);

	/* unduck on same handle while DUCKING → -EBUSY */
	res = pw_duck_handle_unduck(h, "Music", 0);
	pwtest_int_eq(res, -EBUSY);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * REQ-2-3-1: A is DUCKING at level 0.2 (aggressive).
 * B requests level 0.5 (less aggressive → already covered).
 * B gets 0 immediately, no ramp started.
 * System state stays DUCKING.
 */
PWTEST(role_ducking_multi_handle_less_aggressive_noop)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	/* A ducks aggressively (long ramp) */
	res = pw_duck_handle_duck(hA, "Music", 0.2f, 2000);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(hA, "Music"), PW_DUCK_STATE_DUCKING);

	/* B ducks less aggressively → noop, returns 0 */
	res = pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_int_eq(res, 0);

	/* System is still DUCKING (A's ramp in progress) */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	/* B is tracked as DUCKED (its level is already satisfied) */
	pwtest_int_eq(pw_duck_handle_get_state(hB, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * REQ-2-3-2: A is DUCKING at level 0.5.
 * B requests level 0.2 (more aggressive → must wait for A).
 * B is queued; after A completes, B's duck is applied.
 */
PWTEST(role_ducking_multi_handle_more_aggressive_queued)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int res, iters;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	/* A starts a 50ms ramp to 0.5 */
	res = pw_duck_handle_duck(hA, "Music", 0.5f, 50);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_handle_get_state(hA, "Music"), PW_DUCK_STATE_DUCKING);

	/* B requests more aggressive level 0.2 while A is DUCKING → queued */
	res = pw_duck_handle_duck(hB, "Music", 0.2f, 0);
	pwtest_int_eq(res, 0);

	/* System should still be DUCKING (A's ramp) */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	/* Drive loop until A's ramp completes */
	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0;
	     iters < 50 && pw_duck_manager_get_state(d.mgr, "Music") == PW_DUCK_STATE_DUCKING;
	     iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	/*
	 * After A finishes: B's queued request must be processed.
	 * System should have applied B's level 0.2 (immediate, duration=0).
	 */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);
	pwtest_int_eq(pw_duck_handle_get_state(hB, "Music"), PW_DUCK_STATE_DUCKED);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * REQ-2-4: System is DUCKING → unduck from another handle → -EBUSY.
 */
PWTEST(role_ducking_multi_handle_unduck_during_ducking_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	/* A ducks with ramp (so system stays DUCKING) */
	res = pw_duck_handle_duck(hA, "Music", 0.3f, 2000);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	/* B tries to unduck while system is DUCKING → -EBUSY (REQ-2-4) */
	res = pw_duck_handle_unduck(hB, "Music", 0);
	pwtest_int_eq(res, -EBUSY);

	/* System still DUCKING */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * REQ-2-4: System is UNDUCKING → duck from another handle → -EBUSY.
 */
PWTEST(role_ducking_multi_handle_duck_during_unducking_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };
	int res;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	/* A ducks immediately, then unducks with ramp → system UNDUCKING */
	pw_duck_handle_duck(hA, "Music", 0.3f, 0);
	res = pw_duck_handle_unduck(hA, "Music", 2000);
	pwtest_int_eq(res, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKING);

	/* B tries to duck while system is UNDUCKING → -EBUSY (REQ-2-4) */
	res = pw_duck_handle_duck(hB, "Music", 0.2f, 0);
	pwtest_int_eq(res, -EBUSY);

	/* System still UNDUCKING */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKING);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * Multi-handle unduck: when A unducks, effective level recalculates to B's level.
 * A ducked at 0.2, B ducked at 0.5.  After A unducks: volume should restore to 0.5.
 */
PWTEST(role_ducking_multi_handle_unduck_recalculates_level)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	/* Both handles duck; A more aggressive */
	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);

	/* Effective level: min(0.2, 0.5) = 0.2 */
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* A unducks: effective level should now be B's 0.5 */
	pw_duck_handle_unduck(hA, "Music", 0);
	pwtest_bool_true(float_eq(ud->volume, 0.5f));

	/* System still DUCKED because B holds 0.5 */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	/* B unducks: full restore */
	pw_duck_handle_unduck(hB, "Music", 0);
	pwtest_bool_true(float_eq(ud->volume, 1.0f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/* Destroying a handle mid-duck restores level to remaining handles */
PWTEST(role_ducking_handle_destroy_releases_duck)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr);
	hB = pw_duck_manager_create_handle(d.mgr);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* Destroy A → effective level rises to B's 0.5 */
	pw_duck_handle_destroy(hA);
	hA = NULL;
	pwtest_bool_true(float_eq(ud->volume, 0.5f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	/* Destroy B → full restore */
	pw_duck_handle_destroy(hB);
	hB = NULL;
	pwtest_bool_true(float_eq(ud->volume, 1.0f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_impl_node_destroy(node);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * Test suite registration
 * ================================================================ */

PWTEST_SUITE(role_ducking)
{
	/* REQ-1 (single-handle) */
	pwtest_add(role_ducking_module_loads,                    PWTEST_NOARG);
	pwtest_add(role_ducking_initial_state_unducked,          PWTEST_NOARG);
	pwtest_add(role_ducking_duck_reduces_volume,             PWTEST_NOARG);
	pwtest_add(role_ducking_unduck_restores_volume,          PWTEST_NOARG);
	pwtest_add(role_ducking_ducking_in_progress_rejects,     PWTEST_NOARG);
	pwtest_add(role_ducking_ducked_lower_level_accepted,     PWTEST_NOARG);
	pwtest_add(role_ducking_ducked_higher_level_rejected,    PWTEST_NOARG);
	pwtest_add(role_ducking_unducking_lower_level_accepted,  PWTEST_NOARG);
	pwtest_add(role_ducking_unducking_higher_level_rejected, PWTEST_NOARG);
	pwtest_add(role_ducking_state_transitions_immediate,     PWTEST_NOARG);
	pwtest_add(role_ducking_state_transitions_timed,         PWTEST_NOARG);
	pwtest_add(role_ducking_no_volume_no_crash,              PWTEST_NOARG);
	pwtest_add(role_ducking_late_target_gets_current_level,  PWTEST_NOARG);
	pwtest_add(role_ducking_independent_roles,               PWTEST_NOARG);
	pwtest_add(role_ducking_invalid_args_rejected,           PWTEST_NOARG);

	/* REQ-2 (multi-handle) */
	pwtest_add(role_ducking_handle_create_destroy,                        PWTEST_NOARG);
	pwtest_add(role_ducking_handle_busy_rejects,                          PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_less_aggressive_noop,            PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_more_aggressive_queued,          PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_unduck_during_ducking_rejected,  PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_duck_during_unducking_rejected,  PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_unduck_recalculates_level,       PWTEST_NOARG);
	pwtest_add(role_ducking_handle_destroy_releases_duck,                 PWTEST_NOARG);

	return PWTEST_PASS;
}
