/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * module-role-ducking: handle-based, role-targeted audio volume ducking.
 *
 * REQ-1: duck/unduck state machine with duration-based volume ramping.
 * REQ-2: handle-based API with multi-handle concurrency rules.
 */

#include "config.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include <spa/param/props.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/node/node.h>
#include <spa/utils/defs.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

#include <pipewire/impl.h>
#include <pipewire/keys.h>
#include <pipewire/log.h>
#include <pipewire/private.h>

PW_LOG_TOPIC_STATIC(mod_topic, "mod.role-ducking");
#define PW_LOG_TOPIC_DEFAULT mod_topic

#define NAME "role-ducking"

#define MAX_CHANNELS       64
#define MAX_DURATION_MS    5000
#define RAMP_INTERVAL_MS   10
#define RAMP_INTERVAL_NS   ((uint64_t)RAMP_INTERVAL_MS * SPA_NSEC_PER_MSEC)

static const struct spa_dict_item module_props[] = {
	{ PW_KEY_MODULE_AUTHOR,      "PipeWire" },
	{ PW_KEY_MODULE_DESCRIPTION, "Role-based audio ducking (handle API)" },
	{ PW_KEY_MODULE_VERSION,     PACKAGE_VERSION },
};

/* ------------------------------------------------------------------ */
/* State enum (also declared extern in the test file) */

enum pw_duck_state {
	PW_DUCK_STATE_UNDUCKED = 0,
	PW_DUCK_STATE_DUCKING,
	PW_DUCK_STATE_DUCKED,
	PW_DUCK_STATE_UNDUCKING,
};

/* ------------------------------------------------------------------ */
/* Forward declarations */

struct impl;
struct duck_ctx;
static void add_node_to_ctx(struct duck_ctx *ctx, struct pw_impl_node *node);
static void update_ctx_state(struct duck_ctx *ctx);

/* ------------------------------------------------------------------ */
/* Data structures */

/* Per-node tracking inside a duck_ctx */
struct node_data {
	struct spa_list          link;
	struct duck_ctx         *ctx;
	struct pw_impl_node     *node;
	struct spa_hook          node_listener;
	float                    saved_volume;   /* scalar SPA_PROP_volume at registration time */
};

/*
 * One entry per (handle, role) pair.
 * Simultaneously lives in two lists:
 *   handle->role_entries  (via .link)
 *   duck_ctx->active_handles  (via .ctx_link)
 */
struct handle_role_entry {
	struct spa_list          link;
	struct spa_list          ctx_link;

	struct pw_duck_handle   *handle;
	struct duck_ctx         *ctx;
	char                    *target_role;
	enum pw_duck_state       state;
	float                    requested_level;
	uint32_t                 requested_duration_ms;

	bool                     in_active;
	struct spa_source       *completion_timer;
};

/* Per-role ducking state */
struct duck_ctx {
	struct spa_list          link;
	struct impl             *impl;
	char                    *target_role;

	enum pw_duck_state       state;
	float                    current_level;   /* currently applied ratio */
	float                    ramp_from;
	float                    ramp_to;
	uint64_t                 ramp_start_ns;
	uint64_t                 ramp_duration_ns;

	struct spa_source       *timer;
	struct spa_list          target_nodes;
	struct spa_list          active_handles;  /* handle_role_entry.ctx_link */
};

struct pw_duck_handle {
	struct spa_list          link;
	struct pw_duck_manager  *mgr;
	struct spa_list          role_entries;
};

struct pw_duck_manager {
	struct impl             *impl;
};

struct impl {
	struct pw_context       *context;
	struct pw_impl_module   *module;
	struct spa_hook          context_listener;
	struct spa_hook          module_listener;

	struct pw_duck_manager   manager;
	struct spa_list          duck_ctxs;
	struct spa_list          handles;
};

/* ------------------------------------------------------------------ */
/* Helpers */

static uint64_t duck_get_time_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return SPA_TIMESPEC_TO_NSEC(&ts);
}

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

/* ------------------------------------------------------------------ */
/* Volume helpers */

static int volume_read_cb(void *data, int seq, uint32_t id,
		uint32_t index, uint32_t next, struct spa_pod *param)
{
	struct node_data *nd = data;
	struct spa_pod_object *obj = (struct spa_pod_object *)param;
	struct spa_pod_prop *prop;

	(void)seq; (void)index; (void)next;

	if (id != SPA_PARAM_Props)
		return 0;

	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if (prop->key == SPA_PROP_volume) {
			spa_pod_get_float(&prop->value, &nd->saved_volume);
			break;
		}
	}
	return 0;
}

static void save_node_volumes(struct node_data *nd)
{
	pw_impl_node_for_each_param(nd->node, 1, SPA_PARAM_Props,
			0, UINT32_MAX, NULL, volume_read_cb, nd);
}

static void apply_volume_to_node(struct node_data *nd, float level)
{
	char buf[256];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[1];

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b, SPA_PROP_volume,
			SPA_POD_Float(nd->saved_volume * level), 0);
	pw_impl_node_set_param(nd->node, SPA_PARAM_Props, 0,
			spa_pod_builder_pop(&b, &f[0]));
}

static void apply_volume_ramp_to_node(struct node_data *nd, float level, uint32_t duration_ms)
{
	char buf[256];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[1];

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b,
			SPA_PROP_volumeRampTime, SPA_POD_Int((int32_t)duration_ms),
			SPA_PROP_volumeRampStepSamples, SPA_POD_Int(1),
			SPA_PROP_volume, SPA_POD_Float(nd->saved_volume * level),
			0);
	pw_impl_node_set_param(nd->node, SPA_PARAM_Props, 0,
			spa_pod_builder_pop(&b, &f[0]));
}

static void apply_volume_to_all(struct duck_ctx *ctx, float level)
{
	struct node_data *nd;
	spa_list_for_each(nd, &ctx->target_nodes, link)
		apply_volume_to_node(nd, level);
	ctx->current_level = level;
}

static void apply_volume_ramp_to_all(struct duck_ctx *ctx, float level, uint32_t duration_ms)
{
	struct node_data *nd;
	spa_list_for_each(nd, &ctx->target_nodes, link)
		apply_volume_ramp_to_node(nd, level, duration_ms);
	/* current_level is updated by ramp_complete() → apply_volume_to_all() at the end */
}

/* effective level = min over all DUCKED or DUCKING active handles */
static float compute_effective_level(struct duck_ctx *ctx)
{
	struct handle_role_entry *e;
	float min = 1.0f;
	spa_list_for_each(e, &ctx->active_handles, ctx_link) {
		if ((e->state == PW_DUCK_STATE_DUCKED || e->state == PW_DUCK_STATE_DUCKING)
				&& e->requested_level < min)
			min = e->requested_level;
	}
	return min;
}

/* true if there is at least one DUCKED or DUCKING active handle */
static bool has_active_duck_handles(struct duck_ctx *ctx)
{
	struct handle_role_entry *e;
	spa_list_for_each(e, &ctx->active_handles, ctx_link) {
		if (e->state == PW_DUCK_STATE_DUCKED || e->state == PW_DUCK_STATE_DUCKING)
			return true;
	}
	return false;
}

/* ------------------------------------------------------------------ */
/* Current ramp level interpolation */

/*
 * Returns the current interpolated ramp level.
 * If no ramp is active (ramp_duration_ns == 0 or ramp is complete),
 * returns current_level.
 */
static float get_current_ramp_level(struct duck_ctx *ctx)
{
	if (ctx->ramp_duration_ns == 0)
		return ctx->current_level;

	uint64_t elapsed = duck_get_time_ns() - ctx->ramp_start_ns;
	float t = (float)elapsed / (float)ctx->ramp_duration_ns;
	t = clampf(t, 0.0f, 1.0f);
	return ctx->ramp_from + t * (ctx->ramp_to - ctx->ramp_from);
}

/* ------------------------------------------------------------------ */
/* ctx state derivation */

/*
 * Derives ctx->state from the states of all entries in active_handles:
 *   - Any DUCKING entry        → DUCKING
 *   - Any UNDUCKING (no DUCKING) → UNDUCKING
 *   - All DUCKED, no transitioning → DUCKED
 *   - No active duck handles   → UNDUCKED
 */
static void update_ctx_state(struct duck_ctx *ctx)
{
	bool any_ducking   = false;
	bool any_unducking = false;
	bool any_ducked    = false;
	struct handle_role_entry *e;

	spa_list_for_each(e, &ctx->active_handles, ctx_link) {
		switch (e->state) {
		case PW_DUCK_STATE_DUCKING:
			any_ducking = true;
			break;
		case PW_DUCK_STATE_UNDUCKING:
			any_unducking = true;
			break;
		case PW_DUCK_STATE_DUCKED:
			any_ducked = true;
			break;
		default:
			break;
		}
	}

	if (any_ducking)
		ctx->state = PW_DUCK_STATE_DUCKING;
	else if (any_unducking)
		ctx->state = PW_DUCK_STATE_UNDUCKING;
	else if (any_ducked)
		ctx->state = PW_DUCK_STATE_DUCKED;
	else
		ctx->state = PW_DUCK_STATE_UNDUCKED;
}

/* ------------------------------------------------------------------ */
/* Ramp */

static void stop_ramp(struct duck_ctx *ctx)
{
	if (ctx->timer) {
		struct timespec zero = { 0, 0 };
		struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
		pw_loop_update_timer(loop, ctx->timer, &zero, &zero, false);
	}
	ctx->ramp_duration_ns = 0;
}

static void start_ramp(struct duck_ctx *ctx, float from, float to,
		uint32_t duration_ms)
{
	struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
	struct timespec iv = {
		.tv_sec  = 0,
		.tv_nsec = RAMP_INTERVAL_NS,
	};

	ctx->ramp_from        = from;
	ctx->ramp_to          = to;
	ctx->ramp_start_ns    = duck_get_time_ns();
	ctx->ramp_duration_ns = (uint64_t)duration_ms * SPA_NSEC_PER_MSEC;

	pw_loop_update_timer(loop, ctx->timer, &iv, &iv, false);
	apply_volume_ramp_to_all(ctx, to, duration_ms);
}

static void ramp_complete(struct duck_ctx *ctx)
{
	stop_ramp(ctx);
	apply_volume_to_all(ctx, ctx->ramp_to);
	ctx->current_level = ctx->ramp_to;
}

static void ramp_timer_cb(void *data, uint64_t expirations)
{
	struct duck_ctx *ctx = data;
	uint64_t elapsed;
	float t;

	(void)expirations;

	elapsed = duck_get_time_ns() - ctx->ramp_start_ns;

	if (ctx->ramp_duration_ns == 0) {
		t = 1.0f;
	} else {
		t = (float)elapsed / (float)ctx->ramp_duration_ns;
		t = clampf(t, 0.0f, 1.0f);
	}

	/* Volume ramp is handled by audioconvert via SPA_PROP_volumeRampTime;
	 * timer only drives current_level tracking. */
	if (t >= 1.0f)
		ramp_complete(ctx);
}

/* ------------------------------------------------------------------ */
/* Entry completion timer helpers */

static void stop_entry_timer(struct handle_role_entry *e)
{
	if (!e->completion_timer)
		return;
	struct pw_loop *loop = pw_context_get_main_loop(
			e->handle->mgr->impl->context);
	struct timespec zero = { 0, 0 };
	pw_loop_update_timer(loop, e->completion_timer, &zero, &zero, false);
}

static void start_entry_timer(struct handle_role_entry *e, uint32_t duration_ms)
{
	struct pw_loop *loop = pw_context_get_main_loop(
			e->handle->mgr->impl->context);
	struct timespec val = {
		.tv_sec  = duration_ms / 1000,
		.tv_nsec = (uint64_t)(duration_ms % 1000) * SPA_NSEC_PER_MSEC,
	};
	struct timespec zero = { 0, 0 };
	/* one-shot: interval = zero */
	pw_loop_update_timer(loop, e->completion_timer, &val, &zero, false);
}

/* Forward declaration for timer callback */
static void entry_completion_timer_cb(void *data, uint64_t expirations);

/* ------------------------------------------------------------------ */
/* duck_ctx management */

static struct duck_ctx *find_duck_ctx(struct impl *impl, const char *role)
{
	struct duck_ctx *ctx;
	spa_list_for_each(ctx, &impl->duck_ctxs, link) {
		if (spa_streq(ctx->target_role, role))
			return ctx;
	}
	return NULL;
}

static struct duck_ctx *get_or_create_duck_ctx(struct impl *impl, const char *role)
{
	struct duck_ctx *ctx = find_duck_ctx(impl, role);
	if (ctx)
		return ctx;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;

	ctx->impl          = impl;
	ctx->target_role   = strdup(role);
	ctx->state         = PW_DUCK_STATE_UNDUCKED;
	ctx->current_level = 1.0f;
	spa_list_init(&ctx->target_nodes);
	spa_list_init(&ctx->active_handles);

	struct pw_loop *loop = pw_context_get_main_loop(impl->context);
	ctx->timer = pw_loop_add_timer(loop, ramp_timer_cb, ctx);
	if (!ctx->timer) {
		free(ctx->target_role);
		free(ctx);
		return NULL;
	}

	spa_list_append(&impl->duck_ctxs, &ctx->link);

	/* Enumerate existing nodes that match this role */
	struct pw_global *global;
	spa_list_for_each(global, &impl->context->global_list, link) {
		if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
			continue;
		struct pw_impl_node *node = pw_global_get_object(global);
		const struct pw_node_info *info = pw_impl_node_get_info(node);
		if (!info || !info->props)
			continue;
		const char *r = spa_dict_lookup(info->props, PW_KEY_MEDIA_ROLE);
		if (r && spa_streq(r, role))
			add_node_to_ctx(ctx, node);
	}

	return ctx;
}

static void duck_ctx_destroy(struct duck_ctx *ctx)
{
	struct node_data *nd, *nd_tmp;
	struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);

	stop_ramp(ctx);
	pw_loop_destroy_source(loop, ctx->timer);
	ctx->timer = NULL;

	spa_list_for_each_safe(nd, nd_tmp, &ctx->target_nodes, link) {
		spa_hook_remove(&nd->node_listener);
		spa_list_remove(&nd->link);
		free(nd);
	}

	spa_list_remove(&ctx->link);
	free(ctx->target_role);
	free(ctx);
}

/* ------------------------------------------------------------------ */
/* Node tracking */

static void node_destroy_cb(void *data)
{
	struct node_data *nd = data;
	spa_hook_remove(&nd->node_listener);
	spa_list_remove(&nd->link);
	free(nd);
}

static const struct pw_impl_node_events node_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.destroy = node_destroy_cb,
};

static void add_node_to_ctx(struct duck_ctx *ctx, struct pw_impl_node *node)
{
	struct node_data *nd;

	nd = calloc(1, sizeof(*nd));
	if (!nd)
		return;

	nd->ctx          = ctx;
	nd->node         = node;
	nd->saved_volume = 1.0f;   /* default; overwritten by save_node_volumes */
	save_node_volumes(nd);
	spa_list_append(&ctx->target_nodes, &nd->link);

	pw_impl_node_add_listener(node, &nd->node_listener, &node_events, nd);

	if (ctx->state != PW_DUCK_STATE_UNDUCKED)
		apply_volume_to_node(nd, ctx->current_level);
}

static int context_global_added_cb(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct pw_impl_node *node;
	const struct pw_node_info *info;
	const char *role;
	struct duck_ctx *ctx;
	struct node_data *nd;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return 0;

	node = pw_global_get_object(global);
	info = pw_impl_node_get_info(node);
	if (!info || !info->props)
		return 0;

	role = spa_dict_lookup(info->props, PW_KEY_MEDIA_ROLE);
	if (!role)
		return 0;

	ctx = find_duck_ctx(impl, role);
	if (!ctx)
		return 0;

	/* Check not already tracked */
	spa_list_for_each(nd, &ctx->target_nodes, link) {
		if (nd->node == node)
			return 0;
	}

	add_node_to_ctx(ctx, node);
	return 0;
}

static void context_global_added(void *data, struct pw_global *global)
{
	context_global_added_cb(data, global);
}

static const struct pw_context_events context_events = {
	PW_VERSION_CONTEXT_EVENTS,
	.global_added = context_global_added,
};

/* ------------------------------------------------------------------ */
/* handle_role_entry helpers */

static struct handle_role_entry *find_entry(struct pw_duck_handle *handle,
		const char *role)
{
	struct handle_role_entry *e;
	spa_list_for_each(e, &handle->role_entries, link) {
		if (spa_streq(e->target_role, role))
			return e;
	}
	return NULL;
}

static struct handle_role_entry *get_or_create_entry(struct pw_duck_handle *handle,
		const char *role)
{
	struct handle_role_entry *e = find_entry(handle, role);
	if (e)
		return e;

	e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;

	e->handle      = handle;
	e->target_role = strdup(role);
	e->state       = PW_DUCK_STATE_UNDUCKED;
	spa_list_init(&e->ctx_link);
	spa_list_append(&handle->role_entries, &e->link);

	/* Create the per-entry completion timer */
	struct pw_loop *loop = pw_context_get_main_loop(handle->mgr->impl->context);
	e->completion_timer = pw_loop_add_timer(loop, entry_completion_timer_cb, e);
	if (!e->completion_timer) {
		spa_list_remove(&e->link);
		free(e->target_role);
		free(e);
		return NULL;
	}

	return e;
}

static void entry_detach(struct handle_role_entry *e)
{
	if (e->in_active) {
		spa_list_remove(&e->ctx_link);
		e->in_active = false;
	}
	e->ctx = NULL;
}

static void entry_attach_active(struct handle_role_entry *e, struct duck_ctx *ctx)
{
	entry_detach(e);
	e->ctx = ctx;
	spa_list_append(&ctx->active_handles, &e->ctx_link);
	e->in_active = true;
}

/* ------------------------------------------------------------------ */
/* Entry completion timer callback */

static void entry_completion_timer_cb(void *data, uint64_t expirations)
{
	struct handle_role_entry *e = data;
	struct duck_ctx *ctx = e->ctx;

	(void)expirations;

	if (!ctx)
		return;

	if (e->state == PW_DUCK_STATE_DUCKING) {
		/* DUCKING → DUCKED */
		e->state = PW_DUCK_STATE_DUCKED;
		update_ctx_state(ctx);

	} else if (e->state == PW_DUCK_STATE_UNDUCKING) {
		/* UNDUCKING complete: detach entry, recompute effective level */
		struct impl *impl = ctx->impl;
		float effective;
		bool no_more;

		entry_detach(e);
		e->state = PW_DUCK_STATE_UNDUCKED;

		effective = compute_effective_level(ctx);
		no_more   = !has_active_duck_handles(ctx);

		float target = no_more ? 1.0f : effective;
		apply_volume_to_all(ctx, target);
		ctx->current_level = target;

		update_ctx_state(ctx);
		(void)impl;
	}
}

/* ------------------------------------------------------------------ */
/* Module lifecycle */

static void module_destroy(void *data)
{
	struct impl *impl = data;
	struct duck_ctx *ctx, *ctx_tmp;
	struct pw_duck_handle *h, *h_tmp;
	struct handle_role_entry *e, *e_tmp;
	struct pw_loop *loop = pw_context_get_main_loop(impl->context);

	spa_hook_remove(&impl->context_listener);
	spa_hook_remove(&impl->module_listener);

	spa_list_for_each_safe(ctx, ctx_tmp, &impl->duck_ctxs, link)
		duck_ctx_destroy(ctx);

	spa_list_for_each_safe(h, h_tmp, &impl->handles, link) {
		spa_list_for_each_safe(e, e_tmp, &h->role_entries, link) {
			/* entry may already have been detached from ctx during duck_ctx_destroy */
			stop_entry_timer(e);
			if (e->completion_timer) {
				pw_loop_destroy_source(loop, e->completion_timer);
				e->completion_timer = NULL;
			}
			spa_list_remove(&e->link);
			free(e->target_role);
			free(e);
		}
		spa_list_remove(&h->link);
		free(h);
	}

	free(impl);
}

static const struct pw_impl_module_events module_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = module_destroy,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	struct impl *impl;

	PW_LOG_TOPIC_INIT(mod_topic);

	impl = calloc(1, sizeof(*impl));
	if (!impl)
		return -errno;

	pw_log_debug("module %p: new", impl);

	impl->context      = context;
	impl->module       = module;
	impl->manager.impl = impl;
	spa_list_init(&impl->duck_ctxs);
	spa_list_init(&impl->handles);

	/* Store impl for pw_duck_manager_from_module() */
	module->user_data = impl;

	pw_context_add_listener(context, &impl->context_listener,
			&context_events, impl);
	pw_impl_module_add_listener(module, &impl->module_listener,
			&module_events, impl);

	pw_impl_module_update_properties(module, &SPA_DICT_INIT_ARRAY(module_props));

	return 0;
}

/* ================================================================
 * Public API
 * ================================================================ */

SPA_EXPORT
struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module)
{
	struct impl *impl;

	if (!module)
		return NULL;

	impl = module->user_data;
	if (!impl)
		return NULL;

	return &impl->manager;
}

SPA_EXPORT
enum pw_duck_state pw_duck_manager_get_state(struct pw_duck_manager *mgr,
		const char *target_role)
{
	struct duck_ctx *ctx = find_duck_ctx(mgr->impl, target_role);
	if (!ctx)
		return PW_DUCK_STATE_UNDUCKED;
	return ctx->state;
}

SPA_EXPORT
float pw_duck_manager_get_level(struct pw_duck_manager *mgr,
		const char *target_role)
{
	struct duck_ctx *ctx = find_duck_ctx(mgr->impl, target_role);
	if (!ctx)
		return 1.0f;
	return get_current_ramp_level(ctx);
}

SPA_EXPORT
struct pw_duck_handle *pw_duck_manager_create_handle(struct pw_duck_manager *mgr)
{
	struct impl *impl = mgr->impl;
	struct pw_duck_handle *h;

	h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;

	h->mgr = mgr;
	spa_list_init(&h->role_entries);
	spa_list_append(&impl->handles, &h->link);
	return h;
}

/* Release all duck contributions of this handle; used on destroy */
static void handle_release_all(struct pw_duck_handle *handle)
{
	struct handle_role_entry *e;

	spa_list_for_each(e, &handle->role_entries, link) {
		struct duck_ctx *ctx = e->ctx;

		stop_entry_timer(e);

		if (!ctx || !e->in_active)
			continue;

		entry_detach(e);
		e->state = PW_DUCK_STATE_UNDUCKED;

		if (!has_active_duck_handles(ctx)) {
			stop_ramp(ctx);
			apply_volume_to_all(ctx, 1.0f);
			ctx->state = PW_DUCK_STATE_UNDUCKED;
		} else {
			float new_eff = compute_effective_level(ctx);
			if (new_eff > ctx->current_level)
				apply_volume_to_all(ctx, new_eff);
			update_ctx_state(ctx);
		}
	}
}

SPA_EXPORT
void pw_duck_handle_destroy(struct pw_duck_handle *handle)
{
	struct handle_role_entry *e, *tmp;
	struct pw_loop *loop = pw_context_get_main_loop(handle->mgr->impl->context);

	handle_release_all(handle);

	spa_list_for_each_safe(e, tmp, &handle->role_entries, link) {
		stop_entry_timer(e);
		if (e->completion_timer) {
			pw_loop_destroy_source(loop, e->completion_timer);
			e->completion_timer = NULL;
		}
		entry_detach(e);
		spa_list_remove(&e->link);
		free(e->target_role);
		free(e);
	}

	spa_list_remove(&handle->link);
	free(handle);
}

SPA_EXPORT
int pw_duck_handle_duck(struct pw_duck_handle *handle,
		const char *target_role, float level, uint32_t duration_ms)
{
	struct impl *impl = handle->mgr->impl;
	struct handle_role_entry *e;
	struct duck_ctx *ctx;
	float from, effective;

	bool was_unducking = false;

	/* 1. Validate */
	if (level < 0.0f || level > 1.0f)
		return -EINVAL;
	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	/* 2. Get or create entry */
	e = get_or_create_entry(handle, target_role);
	if (!e)
		return -ENOMEM;

	/* 3. REQ-2-2: reject if this handle is mid-DUCKING ramp */
	if (e->state == PW_DUCK_STATE_DUCKING)
		return -EBUSY;

	/* 4. Handle UNDUCKING case for this entry */
	if (e->state == PW_DUCK_STATE_UNDUCKING) {
		ctx = e->ctx;
		from = get_current_ramp_level(ctx);
		/* Only accept if the new level is more aggressive than current */
		if (level >= from)
			return -EBUSY;
		/* Interrupt unduck: stop timer, detach */
		stop_entry_timer(e);
		entry_detach(e);
		e->state = PW_DUCK_STATE_UNDUCKED;
		was_unducking = true;
		/* fall through to normal duck logic */
	}

	/* 5. Get or create duck_ctx */
	ctx = get_or_create_duck_ctx(impl, target_role);
	if (!ctx)
		return -ENOMEM;

	/* REQ-2-4: reject duck from different handle while system is UNDUCKING */
	if (ctx->state == PW_DUCK_STATE_UNDUCKING && !was_unducking)
		return -EBUSY;

	/* 6. If same entry is already DUCKED, check aggressiveness */
	if (e->in_active && e->state == PW_DUCK_STATE_DUCKED) {
		if (level >= e->requested_level)
			return -EBUSY;
		/* More aggressive: detach and re-duck below */
		stop_entry_timer(e);
		entry_detach(e);
		e->state = PW_DUCK_STATE_UNDUCKED;
	}

	/* 7. Get current ramp level as ramp_from */
	from = get_current_ramp_level(ctx);

	/* 8. Record request */
	e->requested_level       = level;
	e->requested_duration_ms = duration_ms;

	e->state = (duration_ms == 0) ? PW_DUCK_STATE_DUCKED : PW_DUCK_STATE_DUCKING;

	/* 9. Attach to active */
	entry_attach_active(e, ctx);

	/* 10. Compute effective level (min over all DUCKED/DUCKING entries) */
	effective = compute_effective_level(ctx);

	/* 11. Apply */
	if (duration_ms == 0) {
		stop_ramp(ctx);
		apply_volume_to_all(ctx, effective);
		ctx->current_level = effective;
		update_ctx_state(ctx);
	} else {
		start_entry_timer(e, duration_ms);
		if (effective < from) {
			stop_ramp(ctx);
			start_ramp(ctx, from, effective, duration_ms);
		} else if (ctx->state == PW_DUCK_STATE_UNDUCKING) {
			/* If we were unducking and this new entry interrupted it but its target is higher
			 * than current from, we should still ramp to the new effective, or if duration > 0,
			 * we can ramp from `from` to `effective`. */
			stop_ramp(ctx);
			start_ramp(ctx, from, effective, duration_ms);
		}
		update_ctx_state(ctx);
	}

	return 0;
}

SPA_EXPORT
int pw_duck_handle_unduck(struct pw_duck_handle *handle,
		const char *target_role, uint32_t duration_ms)
{
	struct impl *impl = handle->mgr->impl;
	struct handle_role_entry *e;
	struct duck_ctx *ctx;
	float from, effective, target;
	bool no_more;

	/* 1. Validate */
	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	/* 2. Find ctx */
	ctx = find_duck_ctx(impl, target_role);

	/* REQ-2-4: reject unduck if system is DUCKING */
	if (ctx && ctx->state == PW_DUCK_STATE_DUCKING)
		return -EBUSY;

	/* 3. Find entry */
	e = find_entry(handle, target_role);

	/* 4. Reject if entry is transitioning */
	if (e && (e->state == PW_DUCK_STATE_DUCKING ||
	          e->state == PW_DUCK_STATE_UNDUCKING))
		return -EBUSY;

	/* 5. (Old REQ-2-4 check for ctx->state == DUCKING is removed) */

	/* 6. Nothing to undo */
	if (!e || !ctx || !e->in_active)
		return 0;

	/* 7. Get current ramp level */
	from = get_current_ramp_level(ctx);

	/* 8. Detach entry */
	stop_entry_timer(e);
	entry_detach(e);
	e->state = PW_DUCK_STATE_UNDUCKED;

	/* 9. Recompute effective level */
	effective = compute_effective_level(ctx);
	no_more   = !has_active_duck_handles(ctx);

	/* 10. Determine target volume */
	target = no_more ? 1.0f : effective;

	/* 11. Apply */
	if (duration_ms == 0) {
		stop_ramp(ctx);
		apply_volume_to_all(ctx, target);
		ctx->current_level = target;
		update_ctx_state(ctx);
	} else {
		e->state = PW_DUCK_STATE_UNDUCKING;
		entry_attach_active(e, ctx);
		start_entry_timer(e, duration_ms);
		stop_ramp(ctx);
		start_ramp(ctx, from, target, duration_ms);
		update_ctx_state(ctx);
	}

	return 0;
}

SPA_EXPORT
enum pw_duck_state pw_duck_handle_get_state(struct pw_duck_handle *handle,
		const char *target_role)
{
	struct handle_role_entry *e = find_entry(handle, target_role);
	if (!e)
		return PW_DUCK_STATE_UNDUCKED;
	return e->state;
}
