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

/* ------------------------------------------------------------------ */
/* Data structures */

/* Per-node tracking inside a duck_ctx */
struct node_data {
	struct spa_list          link;
	struct duck_ctx         *ctx;
	struct pw_impl_node     *node;
	struct spa_hook          node_listener;
	float                    saved_volumes[MAX_CHANNELS];
	uint32_t                 n_channels;
};

/*
 * One entry per (handle, role) pair.
 * Simultaneously lives in two lists:
 *   handle->role_entries  (via .link)
 *   duck_ctx->active_handles or ->pending_handles  (via .ctx_link)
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
	bool                     in_pending;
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
	struct spa_list          pending_handles; /* handle_role_entry.ctx_link */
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

static float lerpf(float a, float b, float t)
{
	return a + (b - a) * t;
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
		if (prop->key == SPA_PROP_channelVolumes) {
			nd->n_channels = spa_pod_copy_array(&prop->value, SPA_TYPE_Float,
					nd->saved_volumes, MAX_CHANNELS);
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
	char buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[1];
	float scaled[MAX_CHANNELS];

	if (nd->n_channels == 0)
		return;

	for (uint32_t i = 0; i < nd->n_channels; i++)
		scaled[i] = nd->saved_volumes[i] * level;

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
			SPA_POD_Array(sizeof(float), SPA_TYPE_Float,
					nd->n_channels, scaled), 0);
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

/* effective level = min over all DUCKED (non-transitioning) active handles */
static float compute_effective_level(struct duck_ctx *ctx)
{
	struct handle_role_entry *e;
	float min = 1.0f;
	spa_list_for_each(e, &ctx->active_handles, ctx_link) {
		if (e->state == PW_DUCK_STATE_DUCKED && e->requested_level < min)
			min = e->requested_level;
	}
	return min;
}

/* true if there is at least one DUCKED (not transitioning) active handle */
static bool has_ducked_handles(struct duck_ctx *ctx)
{
	struct handle_role_entry *e;
	spa_list_for_each(e, &ctx->active_handles, ctx_link) {
		if (e->state == PW_DUCK_STATE_DUCKED)
			return true;
	}
	return false;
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
}

/* Forward declaration */
static void process_pending(struct duck_ctx *ctx);

static void ramp_complete(struct duck_ctx *ctx)
{
	stop_ramp(ctx);
	apply_volume_to_all(ctx, ctx->ramp_to);

	if (ctx->state == PW_DUCK_STATE_DUCKING) {
		ctx->state = PW_DUCK_STATE_DUCKED;

		/* Transition all driving (DUCKING) entries to DUCKED */
		struct handle_role_entry *e;
		spa_list_for_each(e, &ctx->active_handles, ctx_link) {
			if (e->state == PW_DUCK_STATE_DUCKING)
				e->state = PW_DUCK_STATE_DUCKED;
		}

		process_pending(ctx);

	} else if (ctx->state == PW_DUCK_STATE_UNDUCKING) {
		/* Remove the UNDUCKING driver entry from active list */
		struct handle_role_entry *e, *tmp;
		spa_list_for_each_safe(e, tmp, &ctx->active_handles, ctx_link) {
			if (e->state == PW_DUCK_STATE_UNDUCKING) {
				spa_list_remove(&e->ctx_link);
				e->in_active = false;
				e->ctx       = NULL;
				e->state     = PW_DUCK_STATE_UNDUCKED;
			}
		}

		if (!has_ducked_handles(ctx)) {
			/* Full restore */
			apply_volume_to_all(ctx, 1.0f);
			ctx->state = PW_DUCK_STATE_UNDUCKED;
		} else {
			ctx->state = PW_DUCK_STATE_DUCKED;
		}
	}
}

static void ramp_timer_cb(void *data, uint64_t expirations)
{
	struct duck_ctx *ctx = data;
	uint64_t elapsed;
	float t, level;

	(void)expirations;

	elapsed = duck_get_time_ns() - ctx->ramp_start_ns;

	if (ctx->ramp_duration_ns == 0) {
		t = 1.0f;
	} else {
		t = (float)elapsed / (float)ctx->ramp_duration_ns;
		t = clampf(t, 0.0f, 1.0f);
	}

	level = lerpf(ctx->ramp_from, ctx->ramp_to, t);
	apply_volume_to_all(ctx, level);

	if (t >= 1.0f)
		ramp_complete(ctx);
}

static void process_pending(struct duck_ctx *ctx)
{
	struct handle_role_entry *e, *tmp;
	float effective, min_pending;

	if (spa_list_is_empty(&ctx->pending_handles))
		return;

	effective = ctx->current_level;

	/* Find the most aggressive (lowest) pending level */
	min_pending = 1.0f;
	spa_list_for_each(e, &ctx->pending_handles, ctx_link) {
		if (e->requested_level < min_pending)
			min_pending = e->requested_level;
	}

	/* Move all pending to active */
	spa_list_for_each_safe(e, tmp, &ctx->pending_handles, ctx_link) {
		spa_list_remove(&e->ctx_link);
		e->in_pending = false;
		spa_list_append(&ctx->active_handles, &e->ctx_link);
		e->in_active = true;

		/*
		 * If this entry is the most aggressive, it drives the next ramp
		 * (if level < effective).  Less aggressive ones are already satisfied.
		 */
		if (e->requested_level <= min_pending && min_pending < effective)
			e->state = PW_DUCK_STATE_DUCKING;
		else
			e->state = PW_DUCK_STATE_DUCKED;
	}

	if (min_pending < effective) {
		/* Need to duck further */
		uint32_t dur = 0;
		spa_list_for_each(e, &ctx->active_handles, ctx_link) {
			if (e->state == PW_DUCK_STATE_DUCKING) {
				dur = e->requested_duration_ms;
				break;
			}
		}

		ctx->ramp_to  = min_pending;
		ctx->state    = PW_DUCK_STATE_DUCKING;

		if (dur == 0) {
			apply_volume_to_all(ctx, min_pending);
			ctx->state = PW_DUCK_STATE_DUCKED;
			spa_list_for_each(e, &ctx->active_handles, ctx_link)
				e->state = PW_DUCK_STATE_DUCKED;
		} else {
			start_ramp(ctx, effective, min_pending, dur);
		}
	}
}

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
	spa_list_init(&ctx->pending_handles);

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
		if (r && spa_streq(r, role)) {
			struct node_data *nd;
			nd = calloc(1, sizeof(*nd));
			if (!nd)
				continue;
			nd->ctx  = ctx;
			nd->node = node;
			save_node_volumes(nd);
			spa_list_append(&ctx->target_nodes, &nd->link);
			/* node listener added later via context_global_added for new nodes */
		}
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

	nd->ctx  = ctx;
	nd->node = node;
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
	return e;
}

static void entry_detach(struct handle_role_entry *e)
{
	if (e->in_active || e->in_pending) {
		spa_list_remove(&e->ctx_link);
		e->in_active  = false;
		e->in_pending = false;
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

static void entry_attach_pending(struct handle_role_entry *e, struct duck_ctx *ctx)
{
	entry_detach(e);
	e->ctx = ctx;
	spa_list_append(&ctx->pending_handles, &e->ctx_link);
	e->in_pending = true;
}

/* ------------------------------------------------------------------ */
/* Module lifecycle */

static void module_destroy(void *data)
{
	struct impl *impl = data;
	struct duck_ctx *ctx, *ctx_tmp;
	struct pw_duck_handle *h, *h_tmp;
	struct handle_role_entry *e, *e_tmp;

	spa_hook_remove(&impl->context_listener);
	spa_hook_remove(&impl->module_listener);

	spa_list_for_each_safe(ctx, ctx_tmp, &impl->duck_ctxs, link)
		duck_ctx_destroy(ctx);

	spa_list_for_each_safe(h, h_tmp, &impl->handles, link) {
		spa_list_for_each_safe(e, e_tmp, &h->role_entries, link) {
			/* entry may already have been detached from ctx during duck_ctx_destroy */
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

		if (!ctx || !e->in_active)
			continue;

		entry_detach(e);
		e->state = PW_DUCK_STATE_UNDUCKED;

		if (!has_ducked_handles(ctx)) {
			stop_ramp(ctx);
			apply_volume_to_all(ctx, 1.0f);
			ctx->state = PW_DUCK_STATE_UNDUCKED;
		} else {
			float new_eff = compute_effective_level(ctx);
			if (new_eff > ctx->current_level) {
				apply_volume_to_all(ctx, new_eff);
			}
			ctx->state = PW_DUCK_STATE_DUCKED;
		}
	}
}

SPA_EXPORT
void pw_duck_handle_destroy(struct pw_duck_handle *handle)
{
	struct handle_role_entry *e, *tmp;

	handle_release_all(handle);

	spa_list_for_each_safe(e, tmp, &handle->role_entries, link) {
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

	/* Validate */
	if (level < 0.0f || level > 1.0f)
		return -EINVAL;
	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	e = get_or_create_entry(handle, target_role);
	if (!e)
		return -ENOMEM;

	/* REQ-2-2: reject if this handle is mid-DUCKING ramp */
	if (e->state == PW_DUCK_STATE_DUCKING)
		return -EBUSY;

	ctx = get_or_create_duck_ctx(impl, target_role);
	if (!ctx)
		return -ENOMEM;

	/* Handle UNDUCKING cases */
	if (ctx->state == PW_DUCK_STATE_UNDUCKING) {
		if (e->state == PW_DUCK_STATE_UNDUCKING) {
			/*
			 * Same handle interrupting its own unduck (REQ-1):
			 * accept only if the new level is more aggressive than current.
			 */
			if (level >= ctx->current_level)
				return -EBUSY;

			/* Interrupt unduck: stop ramp, detach as unducking */
			stop_ramp(ctx);
			entry_detach(e);
			e->state = PW_DUCK_STATE_UNDUCKED;
			ctx->state = PW_DUCK_STATE_DUCKED; /* will be updated below */
			/* fall through to normal duck logic */
		} else {
			/* REQ-2-4: different handle → reject */
			return -EBUSY;
		}
	}

	/* Handle DUCKING cases */
	if (ctx->state == PW_DUCK_STATE_DUCKING) {
		if (level >= ctx->ramp_to) {
			/* REQ-2-3-1: already covered, noop */
			e->requested_level       = level;
			e->requested_duration_ms = duration_ms;
			e->state                 = PW_DUCK_STATE_DUCKED;
			entry_attach_active(e, ctx);
		} else {
			/* REQ-2-3-2: more aggressive → queue */
			e->requested_level       = level;
			e->requested_duration_ms = duration_ms;
			e->state                 = PW_DUCK_STATE_UNDUCKED;
			entry_attach_pending(e, ctx);
		}
		return 0;
	}

	/* DUCKED: check whether this is a same-handle update or a new handle */
	if (ctx->state == PW_DUCK_STATE_DUCKED) {
		if (e->in_active) {
			/*
			 * Same handle already holds a duck for this role.
			 * Only accept if the new level is strictly more aggressive.
			 */
			if (level >= e->requested_level)
				return -EBUSY;
			/* More aggressive: fall through to re-apply */
		} else {
			/* New handle entering while system is already DUCKED */
			if (level >= ctx->current_level) {
				/* Already at equal or lower level: noop */
				e->requested_level       = level;
				e->requested_duration_ms = duration_ms;
				e->state                 = PW_DUCK_STATE_DUCKED;
				entry_attach_active(e, ctx);
				return 0;
			}
			/* More aggressive: fall through to duck */
		}
	}

	/* Need to duck (lower the volume) */
	e->requested_level       = level;
	e->requested_duration_ms = duration_ms;
	entry_attach_active(e, ctx);

	if (duration_ms == 0) {
		apply_volume_to_all(ctx, level);
		ctx->ramp_to = level;
		ctx->state   = PW_DUCK_STATE_DUCKED;
		e->state     = PW_DUCK_STATE_DUCKED;
	} else {
		ctx->ramp_to = level;
		ctx->state   = PW_DUCK_STATE_DUCKING;
		e->state     = PW_DUCK_STATE_DUCKING;
		start_ramp(ctx, ctx->current_level, level, duration_ms);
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

	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	ctx = find_duck_ctx(impl, target_role);

	/* REQ-2-4: reject unduck if system is DUCKING */
	if (ctx && ctx->state == PW_DUCK_STATE_DUCKING)
		return -EBUSY;

	e = find_entry(handle, target_role);

	/* REQ-2-2: reject if this handle is mid-ramp */
	if (e && (e->state == PW_DUCK_STATE_DUCKING ||
	          e->state == PW_DUCK_STATE_UNDUCKING))
		return -EBUSY;

	if (!e || !ctx || !e->in_active)
		return 0;  /* nothing to undo */

	/* Remove this handle's duck contribution */
	entry_detach(e);
	e->state = PW_DUCK_STATE_UNDUCKED;

	float new_eff = compute_effective_level(ctx);
	bool no_more   = !has_ducked_handles(ctx);

	float target = no_more ? 1.0f : new_eff;

	if (duration_ms == 0) {
		stop_ramp(ctx);
		apply_volume_to_all(ctx, target);
		ctx->state = no_more ? PW_DUCK_STATE_UNDUCKED : PW_DUCK_STATE_DUCKED;
	} else {
		/* Use the entry as an UNDUCKING driver to track state */
		e->state = PW_DUCK_STATE_UNDUCKING;
		entry_attach_active(e, ctx);
		ctx->ramp_to = target;
		ctx->state   = PW_DUCK_STATE_UNDUCKING;
		start_ramp(ctx, ctx->current_level, target, duration_ms);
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
