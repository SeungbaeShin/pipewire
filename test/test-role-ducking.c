/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * Tests for queue-based role ducking.
 *
 * Architecture under test:
 *   - Per-role FIFO request queue; requests process strictly in order.
 *   - Duck: level >= current → instant complete; level < current → ramp.
 *   - Unduck: handle was minimum → ramp to next-min (or 1.0);
 *             handle was not minimum → instant complete.
 *   - No target nodes → always instant complete.
 *   - Complete callback fires after every duck/unduck request finishes.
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
/* Public API from module-role-ducking */

struct pw_duck_manager;
struct pw_duck_handle;

enum pw_duck_state {
	PW_DUCK_STATE_UNDUCKED = 0,
	PW_DUCK_STATE_DUCKING,
	PW_DUCK_STATE_DUCKED,
	PW_DUCK_STATE_UNDUCKING,
};

typedef void (*pw_duck_complete_fn)(void *data, struct pw_duck_handle *handle,
		const char *target_role, bool is_duck);

SPA_EXPORT struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module);
SPA_EXPORT enum pw_duck_state      pw_duck_manager_get_state(struct pw_duck_manager *mgr,
		const char *target_role);
SPA_EXPORT float                   pw_duck_manager_get_level(struct pw_duck_manager *mgr,
		const char *target_role);
SPA_EXPORT struct pw_duck_handle  *pw_duck_manager_create_handle(struct pw_duck_manager *mgr,
		pw_duck_complete_fn complete_fn, void *complete_data);
SPA_EXPORT void                    pw_duck_handle_destroy(struct pw_duck_handle *handle);
SPA_EXPORT int                     pw_duck_handle_duck(struct pw_duck_handle *handle,
		const char *target_role, float level, uint32_t duration_ms);
SPA_EXPORT int                     pw_duck_handle_unduck(struct pw_duck_handle *handle,
		const char *target_role, uint32_t duration_ms);
SPA_EXPORT enum pw_duck_state      pw_duck_handle_get_state(struct pw_duck_handle *handle,
		const char *target_role);

/* ------------------------------------------------------------------ */
/* Minimal test SPA node */

#define TEST_MAX_CHANNELS 64

struct test_node_ud {
	struct spa_node      iface;
	struct spa_hook_list hooks;
	float                volume;
	float                volumes[TEST_MAX_CHANNELS];
	uint32_t             n_channels;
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
	struct spa_result_node_params result = { .id = id, .index = 0, .next = 1 };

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
		if (prop->key == SPA_PROP_volume)
			spa_pod_get_float(&prop->value, &ud->volume);
		else if (prop->key == SPA_PROP_channelVolumes)
			ud->n_channels = spa_pod_copy_array(&prop->value, SPA_TYPE_Float,
					ud->volumes, TEST_MAX_CHANNELS);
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

	props = pw_properties_new(
			PW_KEY_MEDIA_CLASS, "Stream/Output/Audio",
			PW_KEY_MEDIA_ROLE, role,
			NULL);
	if (!props)
		return NULL;

	node = pw_context_create_node(d->context, props, sizeof(struct test_node_ud));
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
	pw_impl_node_register(node, NULL);

	if (ud_out)
		*ud_out = ud;

	return node;
}

/* ================================================================
 * Basic single-handle tests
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

/* duck(duration=0) immediately reduces target volume */
PWTEST(role_ducking_duck_reduces_volume)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 0.8f, 0.6f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 2, &ud);
	pwtest_ptr_notnull(node);

	pwtest_int_eq(pw_duck_handle_duck(h, "Music", 0.2f, 0), 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* unduck(duration=0) restores original volume */
PWTEST(role_ducking_unduck_restores_volume)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 0.8f, 0.6f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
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

/* Full state cycle with duration=0: UNDUCKED → DUCKED → UNDUCKED */
PWTEST(role_ducking_state_transitions_immediate)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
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

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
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

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", &dummy, 0, NULL);
	pwtest_ptr_notnull(node);

	pwtest_int_eq(pw_duck_handle_duck(h, "Music", 0.2f, 0), 0);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Late-registered node immediately gets the current duck level */
PWTEST(role_ducking_late_target_gets_current_level)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[2] = { 1.0f, 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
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

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(h);

	music_node = create_test_node(&d, "Music", music_vols, 1, &music_ud);
	game_node  = create_test_node(&d, "Game",  game_vols,  1, &game_ud);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);

	pwtest_bool_true(float_eq(music_ud->volume, 0.2f));
	pwtest_bool_true(float_eq(game_ud->volume,  1.0f));

	pw_impl_node_destroy(music_node);
	pw_impl_node_destroy(game_node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Invalid arguments are rejected (-EINVAL) */
PWTEST(role_ducking_invalid_args_rejected)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(h);

	pwtest_int_eq(pw_duck_handle_duck(h, "Music", -0.1f, 0),    -EINVAL);
	pwtest_int_eq(pw_duck_handle_duck(h, "Music",  1.1f, 0),    -EINVAL);
	pwtest_int_eq(pw_duck_handle_duck(h, "Music",  0.2f, 5001), -EINVAL);
	pwtest_int_eq(pw_duck_handle_unduck(h, "Music",       5001), -EINVAL);

	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * Complete callback tests
 * ================================================================ */

struct complete_counts {
	int duck_count;
	int unduck_count;
};

static void count_complete_cb(void *data, struct pw_duck_handle *handle,
		const char *role, bool is_duck)
{
	struct complete_counts *c = data;
	(void)handle; (void)role;
	if (is_duck)
		c->duck_count++;
	else
		c->unduck_count++;
}

/* Complete callback fires for duck(duration=0) */
PWTEST(role_ducking_complete_callback_immediate)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(counts.duck_count, 1);
	pwtest_int_eq(counts.unduck_count, 0);

	pw_duck_handle_unduck(h, "Music", 0);
	pwtest_int_eq(counts.duck_count, 1);
	pwtest_int_eq(counts.unduck_count, 1);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Complete callback fires immediately when no target nodes exist */
PWTEST(role_ducking_complete_callback_no_target)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	/* No nodes registered for "Music" */
	pw_duck_handle_duck(h, "Music", 0.2f, 500);
	pwtest_int_eq(counts.duck_count, 1);  /* immediate, no ramp */

	pw_duck_handle_unduck(h, "Music", 500);
	pwtest_int_eq(counts.unduck_count, 1);

	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* Complete callback fires after timed ramp */
PWTEST(role_ducking_complete_callback_timed)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	float init_vols[1] = { 1.0f };
	int iters;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, NULL);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 50);
	pwtest_int_eq(counts.duck_count, 0);  /* not yet */

	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0; iters < 50 && counts.duck_count == 0; iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	pwtest_int_eq(counts.duck_count, 1);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * Queue ordering tests
 * ================================================================ */

/*
 * duck(h, 0.2, 50ms) starts ramp.
 * duck(h, 0.1, 0) is queued behind it.
 * After first completes, second processes immediately (level < current).
 */
PWTEST(role_ducking_queue_duck_sequential)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int iters;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	/* First duck: ramp to 0.2 over 50ms */
	pwtest_int_eq(pw_duck_handle_duck(h, "Music", 0.2f, 50), 0);
	pwtest_int_eq(pw_duck_handle_get_state(h, "Music"), PW_DUCK_STATE_DUCKING);

	/* Second duck queues: not yet started */
	pwtest_int_eq(pw_duck_handle_duck(h, "Music", 0.1f, 0), 0);
	pwtest_int_eq(counts.duck_count, 0);

	/* Wait for first to complete */
	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0; iters < 50 && counts.duck_count < 2; iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	/* Both ducks should have completed, second is more aggressive */
	pwtest_int_eq(counts.duck_count, 2);
	pwtest_bool_true(float_eq(ud->volume, 0.1f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * duck(h, 0.2, 0) → DUCKED.
 * duck(h, 0.5, 0): level 0.5 >= current 0.2 → instant complete, volume rises to 0.5.
 */
PWTEST(role_ducking_queue_duck_higher_level_instant)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 0);
	pwtest_int_eq(counts.duck_count, 1);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* Higher level (less aggressive): instant complete */
	pw_duck_handle_duck(h, "Music", 0.5f, 0);
	pwtest_int_eq(counts.duck_count, 2);
	/* effective = 0.5 (only handle, now at 0.5) */
	pwtest_bool_true(float_eq(ud->volume, 0.5f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * duck(h, 0.2, 50ms) → DUCKING.
 * unduck(h, 0) queues behind.
 * After duck completes, unduck processes: h was minimum → ramp? no, duration=0 → instant.
 * State: UNDUCKED, vol = 1.0.
 */
PWTEST(role_ducking_queue_duck_then_unduck)
{
	struct test_data d = { 0 };
	struct complete_counts counts = { 0, 0 };
	struct pw_duck_handle *h;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int iters;

	pwtest_int_eq(setup(&d), 0);

	h = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &counts);
	pwtest_ptr_notnull(h);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(h, "Music", 0.2f, 50);
	pw_duck_handle_unduck(h, "Music", 0);

	/* unduck queued; duck not finished yet */
	pwtest_int_eq(counts.duck_count, 0);

	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0; iters < 50 && counts.unduck_count == 0; iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	pwtest_int_eq(counts.duck_count,   1);
	pwtest_int_eq(counts.unduck_count, 1);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKED);
	pwtest_bool_true(float_eq(ud->volume, 1.0f));

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(h);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * Unduck behavior: minimum vs non-minimum handle
 * ================================================================ */

/*
 * A at 0.2 (minimum), B at 0.5.
 * B unducks: B was NOT minimum → instant complete, volume stays 0.2.
 */
PWTEST(role_ducking_unduck_non_minimum_instant)
{
	struct test_data d = { 0 };
	struct complete_counts cb_b = { 0, 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	hB = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &cb_b);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* B unducks: B is NOT the minimum (A=0.2 is) → instant complete */
	pw_duck_handle_unduck(hB, "Music", 500);
	pwtest_int_eq(cb_b.unduck_count, 1);        /* fired immediately */
	pwtest_bool_true(float_eq(ud->volume, 0.2f)); /* A still holds 0.2 */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * A at 0.2 (minimum), B at 0.5.
 * A unducks (duration=50ms): A was minimum → ramp to next-min (B's 0.5).
 * After ramp: vol=0.5.
 */
PWTEST(role_ducking_unduck_minimum_ramps_to_next)
{
	struct test_data d = { 0 };
	struct complete_counts cb_a = { 0, 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int iters;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &cb_a);
	hB = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(hA);
	pwtest_ptr_notnull(hB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* A unducks: was minimum, so ramp from 0.2 to 0.5 over 50ms */
	pw_duck_handle_unduck(hA, "Music", 50);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_UNDUCKING);
	pwtest_int_eq(cb_a.unduck_count, 0);  /* ramp in progress */

	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0; iters < 50 && cb_a.unduck_count == 0; iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	pwtest_int_eq(cb_a.unduck_count, 1);
	pwtest_bool_true(float_eq(ud->volume, 0.5f));
	/* B still holds 0.5 */
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/* ================================================================
 * Multi-handle tests
 * ================================================================ */

PWTEST(role_ducking_handle_create_destroy)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *h1, *h2;

	pwtest_int_eq(setup(&d), 0);

	h1 = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	h2 = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	pwtest_ptr_notnull(h1);
	pwtest_ptr_notnull(h2);
	pwtest_ptr_ne(h1, h2);

	pwtest_int_eq(pw_duck_handle_get_state(h1, "Music"), PW_DUCK_STATE_UNDUCKED);
	pwtest_int_eq(pw_duck_handle_get_state(h2, "Music"), PW_DUCK_STATE_UNDUCKED);

	pw_duck_handle_destroy(h1);
	pw_duck_handle_destroy(h2);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * A ducks at 0.5 (50ms ramp).
 * B queues a duck at 0.2 (duration=0).
 * System stays DUCKING while A ramps.
 * After A completes, B processes: 0.2 < 0.5 → instant (duration=0).
 * Final: vol = min(0.5, 0.2) = 0.2.
 */
PWTEST(role_ducking_multi_handle_queue_ordering)
{
	struct test_data d = { 0 };
	struct complete_counts cbA = { 0, 0 }, cbB = { 0, 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };
	int iters;

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &cbA);
	hB = pw_duck_manager_create_handle(d.mgr, count_complete_cb, &cbB);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	/* A starts a 50ms ramp to 0.5 */
	pwtest_int_eq(pw_duck_handle_duck(hA, "Music", 0.5f, 50), 0);
	pwtest_int_eq(pw_duck_handle_get_state(hA, "Music"), PW_DUCK_STATE_DUCKING);

	/* B queues duck at 0.2 — waits for A */
	pwtest_int_eq(pw_duck_handle_duck(hB, "Music", 0.2f, 0), 0);
	pwtest_int_eq(cbA.duck_count, 0);
	pwtest_int_eq(cbB.duck_count, 0);
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKING);

	/* Drive loop until both complete */
	pw_loop_enter(pw_main_loop_get_loop(d.loop));
	for (iters = 0; iters < 50 && cbB.duck_count == 0; iters++)
		pw_loop_iterate(pw_main_loop_get_loop(d.loop), 10);
	pw_loop_leave(pw_main_loop_get_loop(d.loop));

	pwtest_int_eq(cbA.duck_count, 1);
	pwtest_int_eq(cbB.duck_count, 1);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(hA);
	pw_duck_handle_destroy(hB);
	teardown(&d);
	return PWTEST_PASS;
}

/*
 * Both A and B duck immediately (duration=0).
 * A at 0.2, B at 0.5.  Effective = 0.2.
 * A unducks: A was minimum → ramp to 0.5? But duration=0 → instant.
 * B unducks: B was minimum (only one left) → instant to 1.0.
 */
PWTEST(role_ducking_multi_handle_unduck_recalculates_level)
{
	struct test_data d = { 0 };
	struct pw_duck_handle *hA, *hB;
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	float init_vols[1] = { 1.0f };

	pwtest_int_eq(setup(&d), 0);

	hA = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	hB = pw_duck_manager_create_handle(d.mgr, NULL, NULL);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* A unducks (instant): minimum → goes to B's 0.5 */
	pw_duck_handle_unduck(hA, "Music", 0);
	pwtest_bool_true(float_eq(ud->volume, 0.5f));
	pwtest_int_eq(pw_duck_manager_get_state(d.mgr, "Music"), PW_DUCK_STATE_DUCKED);

	/* B unducks (instant): minimum → restores to 1.0 */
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

	hA = pw_duck_manager_create_handle(d.mgr, NULL, NULL);
	hB = pw_duck_manager_create_handle(d.mgr, NULL, NULL);

	node = create_test_node(&d, "Music", init_vols, 1, &ud);
	pwtest_ptr_notnull(node);

	pw_duck_handle_duck(hA, "Music", 0.2f, 0);
	pw_duck_handle_duck(hB, "Music", 0.5f, 0);
	pwtest_bool_true(float_eq(ud->volume, 0.2f));

	/* Destroy A → effective rises to B's 0.5 */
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
	/* Basic single-handle */
	pwtest_add(role_ducking_module_loads,                PWTEST_NOARG);
	pwtest_add(role_ducking_initial_state_unducked,      PWTEST_NOARG);
	pwtest_add(role_ducking_duck_reduces_volume,         PWTEST_NOARG);
	pwtest_add(role_ducking_unduck_restores_volume,      PWTEST_NOARG);
	pwtest_add(role_ducking_state_transitions_immediate, PWTEST_NOARG);
	pwtest_add(role_ducking_state_transitions_timed,     PWTEST_NOARG);
	pwtest_add(role_ducking_no_volume_no_crash,          PWTEST_NOARG);
	pwtest_add(role_ducking_late_target_gets_current_level, PWTEST_NOARG);
	pwtest_add(role_ducking_independent_roles,           PWTEST_NOARG);
	pwtest_add(role_ducking_invalid_args_rejected,       PWTEST_NOARG);

	/* Complete callback */
	pwtest_add(role_ducking_complete_callback_immediate, PWTEST_NOARG);
	pwtest_add(role_ducking_complete_callback_no_target, PWTEST_NOARG);
	pwtest_add(role_ducking_complete_callback_timed,     PWTEST_NOARG);

	/* Queue ordering */
	pwtest_add(role_ducking_queue_duck_sequential,        PWTEST_NOARG);
	pwtest_add(role_ducking_queue_duck_higher_level_instant, PWTEST_NOARG);
	pwtest_add(role_ducking_queue_duck_then_unduck,       PWTEST_NOARG);

	/* Unduck: minimum vs non-minimum */
	pwtest_add(role_ducking_unduck_non_minimum_instant,   PWTEST_NOARG);
	pwtest_add(role_ducking_unduck_minimum_ramps_to_next, PWTEST_NOARG);

	/* Multi-handle */
	pwtest_add(role_ducking_handle_create_destroy,              PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_queue_ordering,        PWTEST_NOARG);
	pwtest_add(role_ducking_multi_handle_unduck_recalculates_level, PWTEST_NOARG);
	pwtest_add(role_ducking_handle_destroy_releases_duck,       PWTEST_NOARG);

	return PWTEST_PASS;
}
