/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * module-role-ducking: queue-based, handle-independent role ducking.
 *
 * Architecture:
 *   Each role has a single FIFO request queue.  Any handle's duck/unduck
 *   request is appended to the queue and processed strictly in order —
 *   the next request starts only after the current one fires its complete
 *   callback.
 *
 * Duck processing (when request reaches the front):
 *   - No target nodes present          → immediate complete (no ramp needed)
 *   - requested level >= current level → no ramp; commit and complete immediately
 *   - requested level <  current level → ramp to new level over duration_ms,
 *                                        then complete
 *
 * Unduck processing (when request reaches the front):
 *   - Handle was the minimum-level contributor
 *                                      → ramp to next-minimum (or 1.0) over
 *                                        duration_ms, then complete
 *   - Handle was NOT the minimum       → no ramp; remove commit and complete
 *                                        immediately
 *
 * Complete callback:
 *   Registered per handle at creation time.  Called on the main loop thread
 *   after each duck or unduck request finishes.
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

#define MAX_DURATION_MS    5000
#define RAMP_INTERVAL_MS   10
#define RAMP_INTERVAL_NS   ((uint64_t)RAMP_INTERVAL_MS * SPA_NSEC_PER_MSEC)

static const struct spa_dict_item module_props[] = {
	{ PW_KEY_MODULE_AUTHOR,      "PipeWire" },
	{ PW_KEY_MODULE_DESCRIPTION, "Role-based audio ducking (queue-based handle API)" },
	{ PW_KEY_MODULE_VERSION,     PACKAGE_VERSION },
};

/* ------------------------------------------------------------------ */
/* State enum (also declared extern in tool/test files) */

enum pw_duck_state {
	PW_DUCK_STATE_UNDUCKED = 0,
	PW_DUCK_STATE_DUCKING,
	PW_DUCK_STATE_DUCKED,
	PW_DUCK_STATE_UNDUCKING,
};

struct pw_duck_handle;

/* Complete callback: called after each duck or unduck request finishes. */
typedef void (*pw_duck_complete_fn)(void *data, struct pw_duck_handle *handle,
		const char *target_role, bool is_duck);

/* ------------------------------------------------------------------ */
/* Forward declarations */

struct impl;
struct duck_ctx;
static void add_node_to_ctx(struct duck_ctx *ctx, struct pw_impl_node *node);
static void process_next(struct duck_ctx *ctx);

/* ------------------------------------------------------------------ */
/* Data structures */

/* Per-node tracking */
struct node_data {
	struct spa_list          link;
	struct duck_ctx         *ctx;
	struct pw_impl_node     *node;
	struct spa_hook          node_listener;
	float                    saved_volume;
};

/* One entry in the request queue (duck or unduck) */
struct duck_req {
	struct spa_list          link;
	struct pw_duck_handle   *handle;
	bool                     is_duck;
	float                    level;       /* duck only */
	uint32_t                 duration_ms;
};

/* Committed duck level per handle (handle has reached DUCKED state) */
struct committed_entry {
	struct spa_list          link;
	struct pw_duck_handle   *handle;
	float                    level;
};

/* Per-role state */
struct duck_ctx {
	struct spa_list          link;
	struct impl             *impl;
	char                    *target_role;

	float                    current_level;   /* effective level applied */
	float                    ramp_from;
	float                    ramp_to;
	uint64_t                 ramp_start_ns;
	uint64_t                 ramp_duration_ns;

	struct spa_list          queue;           /* pending duck_req */
	struct duck_req         *active;          /* request being processed */
	struct spa_source       *ramp_timer;      /* 10 ms tick for get_level() */
	struct spa_source       *completion_timer;/* one-shot → complete + next */

	struct spa_list          committed;       /* committed_entry list */
	struct spa_list          target_nodes;
};

struct pw_duck_handle {
	struct spa_list          link;
	struct pw_duck_manager  *mgr;
	pw_duck_complete_fn      complete_fn;
	void                    *complete_data;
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
/* Committed-entry helpers */

static struct committed_entry *find_committed(struct duck_ctx *ctx,
		struct pw_duck_handle *handle)
{
	struct committed_entry *ce;
	spa_list_for_each(ce, &ctx->committed, link)
		if (ce->handle == handle)
			return ce;
	return NULL;
}

static void set_committed(struct duck_ctx *ctx, struct pw_duck_handle *handle,
		float level)
{
	struct committed_entry *ce = find_committed(ctx, handle);
	if (!ce) {
		ce = calloc(1, sizeof(*ce));
		if (!ce)
			return;
		ce->handle = handle;
		spa_list_append(&ctx->committed, &ce->link);
	}
	ce->level = level;
}

static void remove_committed(struct duck_ctx *ctx, struct pw_duck_handle *handle)
{
	struct committed_entry *ce = find_committed(ctx, handle);
	if (ce) {
		spa_list_remove(&ce->link);
		free(ce);
	}
}

/* Min level across all committed entries (1.0 if list is empty) */
static float compute_effective_level(struct duck_ctx *ctx)
{
	struct committed_entry *ce;
	float min = 1.0f;
	spa_list_for_each(ce, &ctx->committed, link)
		if (ce->level < min)
			min = ce->level;
	return min;
}

/* Min level across all committed entries EXCLUDING one handle */
static float compute_effective_without(struct duck_ctx *ctx,
		struct pw_duck_handle *handle)
{
	struct committed_entry *ce;
	float min = 1.0f;
	spa_list_for_each(ce, &ctx->committed, link) {
		if (ce->handle == handle)
			continue;
		if (ce->level < min)
			min = ce->level;
	}
	return min;
}

/* True if handle holds the current minimum (or tied for minimum) */
static bool is_minimum_handle(struct duck_ctx *ctx, struct pw_duck_handle *handle)
{
	struct committed_entry *ce = find_committed(ctx, handle);
	if (!ce)
		return false;
	return (ce->level <= compute_effective_level(ctx));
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

static void apply_volume_ramp_to_node(struct node_data *nd, float level,
		uint32_t duration_ms)
{
	char buf[256];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	struct spa_pod_frame f[1];

	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b,
			SPA_PROP_volumeRampTime,        SPA_POD_Int((int32_t)duration_ms),
			SPA_PROP_volumeRampStepSamples, SPA_POD_Int(1),
			SPA_PROP_volume,                SPA_POD_Float(nd->saved_volume * level),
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

static void apply_volume_ramp_to_all(struct duck_ctx *ctx, float level,
		uint32_t duration_ms)
{
	struct node_data *nd;
	spa_list_for_each(nd, &ctx->target_nodes, link)
		apply_volume_ramp_to_node(nd, level, duration_ms);
}

/* ------------------------------------------------------------------ */
/* Ramp level interpolation (for get_level()) */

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
/* Ramp helpers */

static void stop_ramp(struct duck_ctx *ctx)
{
	if (ctx->ramp_timer) {
		struct timespec zero = { 0, 0 };
		struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
		pw_loop_update_timer(loop, ctx->ramp_timer, &zero, &zero, false);
	}
	ctx->ramp_duration_ns = 0;
}

static void ramp_timer_cb(void *data, uint64_t expirations)
{
	/* Only drives current_level tracking for get_level().
	 * Actual completion is driven by completion_timer. */
	struct duck_ctx *ctx = data;
	(void)expirations;

	if (ctx->ramp_duration_ns == 0)
		return;
	uint64_t elapsed = duck_get_time_ns() - ctx->ramp_start_ns;
	if (elapsed >= ctx->ramp_duration_ns) {
		stop_ramp(ctx);
		ctx->current_level = ctx->ramp_to;
	}
}

static void start_ramp(struct duck_ctx *ctx, float from, float to,
		uint32_t duration_ms)
{
	struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
	struct timespec iv = { .tv_sec = 0, .tv_nsec = RAMP_INTERVAL_NS };

	ctx->ramp_from        = from;
	ctx->ramp_to          = to;
	ctx->ramp_start_ns    = duck_get_time_ns();
	ctx->ramp_duration_ns = (uint64_t)duration_ms * SPA_NSEC_PER_MSEC;

	pw_loop_update_timer(loop, ctx->ramp_timer, &iv, &iv, false);
	apply_volume_ramp_to_all(ctx, to, duration_ms);
}

/* ------------------------------------------------------------------ */
/* Completion */

/* fire_complete: notify caller, free request, advance queue */
static void fire_complete(struct duck_ctx *ctx, struct duck_req *req)
{
	struct pw_duck_handle *handle = req->handle;
	const char *role = ctx->target_role;
	bool is_duck = req->is_duck;

	free(req);
	ctx->active = NULL;

	if (handle->complete_fn)
		handle->complete_fn(handle->complete_data, handle, role, is_duck);

	process_next(ctx);
}

static void completion_timer_cb(void *data, uint64_t expirations)
{
	struct duck_ctx *ctx = data;
	struct duck_req *req = ctx->active;
	struct pw_loop *loop;
	struct timespec zero = { 0, 0 };

	(void)expirations;
	if (!req)
		return;

	loop = pw_context_get_main_loop(ctx->impl->context);
	pw_loop_update_timer(loop, ctx->completion_timer, &zero, &zero, false);
	stop_ramp(ctx);

	ctx->current_level = ctx->ramp_to;
	apply_volume_to_all(ctx, ctx->ramp_to);

	fire_complete(ctx, req);
}

/* ------------------------------------------------------------------ */
/* Request execution */

static void arm_completion_timer(struct duck_ctx *ctx, uint32_t duration_ms)
{
	struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
	struct timespec val = {
		.tv_sec  = duration_ms / 1000,
		.tv_nsec = (uint64_t)(duration_ms % 1000) * SPA_NSEC_PER_MSEC,
	};
	struct timespec zero = { 0, 0 };
	pw_loop_update_timer(loop, ctx->completion_timer, &val, &zero, false);
}

static void execute_duck(struct duck_ctx *ctx, struct duck_req *req)
{
	float old_level = ctx->current_level;

	/* Record committed level for this handle */
	set_committed(ctx, req->handle, req->level);

	float new_level = compute_effective_level(ctx);

	if (req->duration_ms == 0 || req->level >= old_level) {
		/* Instant: no ramp requested, or level doesn't make things worse */
		stop_ramp(ctx);
		apply_volume_to_all(ctx, new_level);
		ctx->ramp_duration_ns = 0;
		fire_complete(ctx, req);
	} else {
		/* Ramp from current down to new_level */
		ctx->ramp_to = new_level;
		start_ramp(ctx, old_level, new_level, req->duration_ms);
		arm_completion_timer(ctx, req->duration_ms);
	}
}

static void execute_unduck(struct duck_ctx *ctx, struct duck_req *req)
{
	float old_level = ctx->current_level;
	bool was_min = is_minimum_handle(ctx, req->handle);
	float new_level = compute_effective_without(ctx, req->handle);

	/* Remove committed entry */
	remove_committed(ctx, req->handle);

	if (!was_min || req->duration_ms == 0) {
		/* Instant: handle was not the minimum, or no ramp requested */
		stop_ramp(ctx);
		apply_volume_to_all(ctx, new_level);
		ctx->ramp_duration_ns = 0;
		fire_complete(ctx, req);
	} else {
		/* Ramp from current up to next-minimum (or 1.0) */
		ctx->ramp_to = new_level;
		start_ramp(ctx, old_level, new_level, req->duration_ms);
		arm_completion_timer(ctx, req->duration_ms);
	}
}

static void process_next(struct duck_ctx *ctx)
{
	struct duck_req *req;

	if (ctx->active)
		return;
	if (spa_list_is_empty(&ctx->queue))
		return;

	req = spa_list_first(&ctx->queue, struct duck_req, link);
	spa_list_remove(&req->link);
	ctx->active = req;

	/* No target nodes → immediate complete (no audio to duck) */
	if (spa_list_is_empty(&ctx->target_nodes)) {
		if (req->is_duck)
			set_committed(ctx, req->handle, req->level);
		else
			remove_committed(ctx, req->handle);
		fire_complete(ctx, req);
		return;
	}

	if (req->is_duck)
		execute_duck(ctx, req);
	else
		execute_unduck(ctx, req);
}

/* ------------------------------------------------------------------ */
/* duck_ctx management */

static struct duck_ctx *find_duck_ctx(struct impl *impl, const char *role)
{
	struct duck_ctx *ctx;
	spa_list_for_each(ctx, &impl->duck_ctxs, link)
		if (spa_streq(ctx->target_role, role))
			return ctx;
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
	ctx->current_level = 1.0f;
	spa_list_init(&ctx->queue);
	spa_list_init(&ctx->committed);
	spa_list_init(&ctx->target_nodes);

	struct pw_loop *loop = pw_context_get_main_loop(impl->context);
	ctx->ramp_timer       = pw_loop_add_timer(loop, ramp_timer_cb,       ctx);
	ctx->completion_timer = pw_loop_add_timer(loop, completion_timer_cb, ctx);
	if (!ctx->ramp_timer || !ctx->completion_timer) {
		if (ctx->ramp_timer)
			pw_loop_destroy_source(loop, ctx->ramp_timer);
		if (ctx->completion_timer)
			pw_loop_destroy_source(loop, ctx->completion_timer);
		free(ctx->target_role);
		free(ctx);
		return NULL;
	}

	spa_list_append(&impl->duck_ctxs, &ctx->link);

	/* Scan existing nodes */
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
	struct committed_entry *ce, *ce_tmp;
	struct duck_req *req, *req_tmp;
	struct pw_loop *loop = pw_context_get_main_loop(ctx->impl->context);
	struct timespec zero = { 0, 0 };

	pw_loop_update_timer(loop, ctx->ramp_timer,       &zero, &zero, false);
	pw_loop_update_timer(loop, ctx->completion_timer, &zero, &zero, false);
	pw_loop_destroy_source(loop, ctx->ramp_timer);
	pw_loop_destroy_source(loop, ctx->completion_timer);
	ctx->ramp_timer = ctx->completion_timer = NULL;

	if (ctx->active) { free(ctx->active); ctx->active = NULL; }
	spa_list_for_each_safe(req, req_tmp, &ctx->queue, link) {
		spa_list_remove(&req->link);
		free(req);
	}
	spa_list_for_each_safe(ce, ce_tmp, &ctx->committed, link) {
		spa_list_remove(&ce->link);
		free(ce);
	}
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
	nd->saved_volume = 1.0f;
	save_node_volumes(nd);
	spa_list_append(&ctx->target_nodes, &nd->link);
	pw_impl_node_add_listener(node, &nd->node_listener, &node_events, nd);

	if (ctx->current_level < 1.0f)
		apply_volume_to_node(nd, ctx->current_level);
}

static void context_global_added(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct pw_impl_node *node;
	const struct pw_node_info *info;
	const char *role;
	struct duck_ctx *ctx;
	struct node_data *nd;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return;

	node = pw_global_get_object(global);
	info = pw_impl_node_get_info(node);
	if (!info || !info->props)
		return;

	role = spa_dict_lookup(info->props, PW_KEY_MEDIA_ROLE);
	if (!role)
		return;

	ctx = find_duck_ctx(impl, role);
	if (!ctx)
		return;

	spa_list_for_each(nd, &ctx->target_nodes, link)
		if (nd->node == node)
			return;

	add_node_to_ctx(ctx, node);
}

static const struct pw_context_events context_events = {
	PW_VERSION_CONTEXT_EVENTS,
	.global_added = context_global_added,
};

/* ------------------------------------------------------------------ */
/* Module lifecycle */

static void module_destroy(void *data)
{
	struct impl *impl = data;
	struct duck_ctx *ctx, *ctx_tmp;
	struct pw_duck_handle *h, *h_tmp;

	spa_hook_remove(&impl->context_listener);
	spa_hook_remove(&impl->module_listener);

	spa_list_for_each_safe(ctx, ctx_tmp, &impl->duck_ctxs, link)
		duck_ctx_destroy(ctx);

	spa_list_for_each_safe(h, h_tmp, &impl->handles, link) {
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

	impl->context      = context;
	impl->module       = module;
	impl->manager.impl = impl;
	spa_list_init(&impl->duck_ctxs);
	spa_list_init(&impl->handles);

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

	if (ctx->active) {
		if (ctx->active->is_duck)
			return (ctx->ramp_duration_ns > 0) ?
				PW_DUCK_STATE_DUCKING : PW_DUCK_STATE_DUCKED;
		else
			return (ctx->ramp_duration_ns > 0) ?
				PW_DUCK_STATE_UNDUCKING : PW_DUCK_STATE_UNDUCKED;
	}
	return (ctx->current_level < 1.0f) ?
		PW_DUCK_STATE_DUCKED : PW_DUCK_STATE_UNDUCKED;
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

/*
 * pw_duck_manager_create_handle:
 *   complete_fn  - called when each duck/unduck request completes (may be NULL)
 *   complete_data - opaque pointer passed back to complete_fn
 */
SPA_EXPORT
struct pw_duck_handle *pw_duck_manager_create_handle(struct pw_duck_manager *mgr,
		pw_duck_complete_fn complete_fn, void *complete_data)
{
	struct impl *impl = mgr->impl;
	struct pw_duck_handle *h;

	h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;

	h->mgr           = mgr;
	h->complete_fn   = complete_fn;
	h->complete_data = complete_data;
	spa_list_append(&impl->handles, &h->link);
	return h;
}

SPA_EXPORT
void pw_duck_handle_destroy(struct pw_duck_handle *handle)
{
	struct impl *impl = handle->mgr->impl;
	struct duck_ctx *ctx, *ctx_tmp;
	struct duck_req *req, *req_tmp;
	struct pw_loop *loop = pw_context_get_main_loop(impl->context);
	struct timespec zero = { 0, 0 };

	spa_list_for_each_safe(ctx, ctx_tmp, &impl->duck_ctxs, link) {
		bool was_active = (ctx->active && ctx->active->handle == handle);

		/* Remove queued requests for this handle */
		spa_list_for_each_safe(req, req_tmp, &ctx->queue, link) {
			if (req->handle == handle) {
				spa_list_remove(&req->link);
				free(req);
			}
		}

		/* Cancel active request */
		if (was_active) {
			pw_loop_update_timer(loop, ctx->completion_timer, &zero, &zero, false);
			stop_ramp(ctx);
			free(ctx->active);
			ctx->active = NULL;
		}

		/* Remove committed entry and restore volume */
		remove_committed(ctx, handle);
		float new_eff = compute_effective_level(ctx);
		if (was_active || new_eff != ctx->current_level)
			apply_volume_to_all(ctx, new_eff);

		if (was_active)
			process_next(ctx);
	}

	spa_list_remove(&handle->link);
	free(handle);
}

SPA_EXPORT
int pw_duck_handle_duck(struct pw_duck_handle *handle,
		const char *target_role, float level, uint32_t duration_ms)
{
	struct impl *impl = handle->mgr->impl;
	struct duck_req *req;
	struct duck_ctx *ctx;

	if (level < 0.0f || level > 1.0f)
		return -EINVAL;
	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	ctx = get_or_create_duck_ctx(impl, target_role);
	if (!ctx)
		return -ENOMEM;

	req = calloc(1, sizeof(*req));
	if (!req)
		return -ENOMEM;

	req->handle      = handle;
	req->is_duck     = true;
	req->level       = level;
	req->duration_ms = duration_ms;

	spa_list_append(&ctx->queue, &req->link);
	process_next(ctx);
	return 0;
}

SPA_EXPORT
int pw_duck_handle_unduck(struct pw_duck_handle *handle,
		const char *target_role, uint32_t duration_ms)
{
	struct impl *impl = handle->mgr->impl;
	struct duck_req *req;
	struct duck_ctx *ctx;

	if (duration_ms > MAX_DURATION_MS)
		return -EINVAL;

	ctx = find_duck_ctx(impl, target_role);
	if (!ctx)
		return 0;

	req = calloc(1, sizeof(*req));
	if (!req)
		return -ENOMEM;

	req->handle      = handle;
	req->is_duck     = false;
	req->duration_ms = duration_ms;

	spa_list_append(&ctx->queue, &req->link);
	process_next(ctx);
	return 0;
}

/*
 * pw_duck_handle_get_state: per-handle state query.
 *   DUCKING  – this handle's duck is currently being ramped
 *   DUCKED   – this handle has a committed duck entry and is idle
 *   UNDUCKING – this handle's unduck is currently being ramped
 *   UNDUCKED – handle has no committed entry and is not transitioning
 */
SPA_EXPORT
enum pw_duck_state pw_duck_handle_get_state(struct pw_duck_handle *handle,
		const char *target_role)
{
	struct impl *impl = handle->mgr->impl;
	struct duck_ctx *ctx = find_duck_ctx(impl, target_role);
	if (!ctx)
		return PW_DUCK_STATE_UNDUCKED;

	if (ctx->active && ctx->active->handle == handle) {
		if (ctx->active->is_duck)
			return (ctx->ramp_duration_ns > 0) ?
				PW_DUCK_STATE_DUCKING : PW_DUCK_STATE_DUCKED;
		else
			return (ctx->ramp_duration_ns > 0) ?
				PW_DUCK_STATE_UNDUCKING : PW_DUCK_STATE_UNDUCKED;
	}

	return find_committed(ctx, handle) ?
		PW_DUCK_STATE_DUCKED : PW_DUCK_STATE_UNDUCKED;
}
