/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * pw-duck-demo: Audible demonstration of role-based ducking.
 *
 * Plays a 440 Hz sine wave at "Music" role, then:
 *   t=2s : duck "Music" to 20% over 1 s   (volume drops — you hear it)
 *   t=5s : unduck "Music" over 1 s         (volume comes back)
 *   t=7s : exit
 *
 * Run from the build directory:
 *   PIPEWIRE_MODULE_DIR=./src/modules ./pw-duck-demo
 */

#include "config.h"

#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <signal.h>

#include <spa/param/audio/format-utils.h>
#include <spa/utils/defs.h>

#include <pipewire/pipewire.h>
#include <pipewire/impl.h>

/* ------------------------------------------------------------------ */
/* Public API from module-role-ducking (symbols available via link_with) */

struct pw_duck_manager;
struct pw_duck_handle;

SPA_EXPORT struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module);
typedef void (*pw_duck_complete_fn)(void *data, struct pw_duck_handle *handle,
		const char *target_role, bool is_duck);
SPA_EXPORT struct pw_duck_handle  *pw_duck_manager_create_handle(struct pw_duck_manager *mgr,
                                       pw_duck_complete_fn complete_fn, void *complete_data);
SPA_EXPORT void                    pw_duck_handle_destroy(struct pw_duck_handle *handle);
SPA_EXPORT int                     pw_duck_handle_duck(struct pw_duck_handle *handle,
                                       const char *target_role, float level, uint32_t duration_ms);
SPA_EXPORT int                     pw_duck_handle_unduck(struct pw_duck_handle *handle,
                                       const char *target_role, uint32_t duration_ms);

/* ------------------------------------------------------------------ */

#define RATE        44100
#define CHANNELS    2
#define VOLUME      0.5f
#define FREQ_HZ     440.0f

struct data {
	struct pw_main_loop    *loop;
	struct pw_context      *context;
	struct pw_core         *core;
	struct pw_stream       *stream;
	struct spa_hook         stream_listener;

	struct pw_impl_module  *duck_module;
	struct pw_duck_manager *mgr;
	struct pw_duck_handle  *handle;

	struct spa_source      *timer;
	int                     phase;

	float                   accumulator;
	struct pw_impl_node    *dummy_node;
};

struct tnode_data {
	struct spa_node iface;
	struct pw_stream *stream;
};

static int tnode_set_param(void *object, uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	struct tnode_data *td = object;
	if (td->stream) {
		pw_stream_set_param(td->stream, id, param);
	}
	return 0;
}

static const struct spa_node_methods tnode_methods = {
	SPA_VERSION_NODE_METHODS,
	.set_param = tnode_set_param,
};

static void fill_f32(struct data *d, float *dst, int n_frames)
{
	float step = (float)(2.0 * M_PI) * FREQ_HZ / RATE;
	int i, c;

	for (i = 0; i < n_frames; i++) {
		float val = sinf(d->accumulator) * VOLUME;
		d->accumulator += step;
		if (d->accumulator >= (float)(2.0 * M_PI))
			d->accumulator -= (float)(2.0 * M_PI);
		for (c = 0; c < CHANNELS; c++)
			*dst++ = val;
	}
}

static void on_process(void *userdata)
{
	struct data *data = userdata;
	struct pw_buffer *b;
	struct spa_buffer *buf;
	int n_frames, stride;
	float *p;

	b = pw_stream_dequeue_buffer(data->stream);
	if (!b) {
		pw_log_warn("out of buffers");
		return;
	}

	buf = b->buffer;
	p   = buf->datas[0].data;
	if (!p) {
		pw_stream_queue_buffer(data->stream, b);
		return;
	}

	stride   = sizeof(float) * CHANNELS;
	n_frames = (int)(buf->datas[0].maxsize / (uint32_t)stride);
	if (b->requested)
		n_frames = SPA_MIN(n_frames, (int)b->requested);

	fill_f32(data, p, n_frames);

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = stride;
	buf->datas[0].chunk->size   = (uint32_t)(n_frames * stride);

	pw_stream_queue_buffer(data->stream, b);
}

static void schedule_timer(struct data *data, int seconds)
{
	struct timespec ts = { .tv_sec = seconds, .tv_nsec = 0 };
	pw_loop_update_timer(pw_main_loop_get_loop(data->loop),
			data->timer, &ts, NULL, false);
}

static void on_timer(void *userdata, uint64_t expirations)
{
	struct data *data = userdata;

	switch (data->phase) {
	case 0:
		printf(">> t=2s: ducking Music to 20%% over 1 s ...\n");
		pw_duck_handle_duck(data->handle, "Music", 0.2f, 1000);
		data->phase = 1;
		schedule_timer(data, 3); /* unduck at t=5s */
		break;
	case 1:
		printf(">> t=5s: unducking Music over 1 s ...\n");
		pw_duck_handle_unduck(data->handle, "Music", 1000);
		data->phase = 2;
		schedule_timer(data, 2); /* quit at t=7s */
		break;
	case 2:
		printf(">> t=7s: done.\n");
		pw_main_loop_quit(data->loop);
		break;
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

static void do_quit(void *userdata, int signal_number)
{
	struct data *data = userdata;
	pw_main_loop_quit(data->loop);
}

int main(int argc, char *argv[])
{
	struct data data = { 0 };
	const struct spa_pod *params[1];
	uint32_t n_params = 0;
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	int res = 0;

	pw_init(&argc, &argv);

	data.loop = pw_main_loop_new(NULL);
	if (!data.loop) {
		fprintf(stderr, "failed to create main loop: %m\n");
		res = -errno; goto done;
	}

	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT,  do_quit, &data);
	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGTERM, do_quit, &data);

	data.context = pw_context_new(pw_main_loop_get_loop(data.loop), NULL, 0);
	if (!data.context) {
		fprintf(stderr, "failed to create context: %m\n");
		res = -errno; goto done;
	}

	data.duck_module = pw_context_load_module(data.context,
			"libpipewire-module-role-ducking", NULL, NULL);
	if (!data.duck_module) {
		fprintf(stderr, "failed to load module-role-ducking\n");
		fprintf(stderr, "hint: set PIPEWIRE_MODULE_DIR=./build/src/modules\n");
		res = -ENOENT; goto done;
	}

	data.mgr    = pw_duck_manager_from_module(data.duck_module);
	data.handle = pw_duck_manager_create_handle(data.mgr, NULL, NULL);

	data.core = pw_context_connect(data.context, NULL, 0);
	if (!data.core) {
		fprintf(stderr, "failed to connect to PipeWire daemon: %m\n");
		res = -errno; goto done;
	}

	data.stream = pw_stream_new(data.core, "duck-demo",
			pw_properties_new(
				PW_KEY_MEDIA_TYPE,     "Audio",
				PW_KEY_MEDIA_CATEGORY, "Playback",
				PW_KEY_MEDIA_ROLE,     "Music",
				NULL));
	if (!data.stream) {
		fprintf(stderr, "failed to create stream: %m\n");
		res = -errno; goto done;
	}

	pw_stream_add_listener(data.stream, &data.stream_listener,
			&stream_events, &data);

	params[n_params++] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format   = SPA_AUDIO_FORMAT_F32,
				.channels = CHANNELS,
				.rate     = RATE));

	pw_stream_connect(data.stream,
			PW_DIRECTION_OUTPUT,
			PW_ID_ANY,
			PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS |
			PW_STREAM_FLAG_RT_PROCESS,
			params, n_params);

	data.dummy_node = pw_context_create_node(data.context,
			pw_properties_new(PW_KEY_MEDIA_ROLE, "Music", NULL),
			sizeof(struct tnode_data));
	if (data.dummy_node) {
		struct tnode_data *td = pw_impl_node_get_user_data(data.dummy_node);
		td->stream = data.stream;
		td->iface.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE,
			&tnode_methods, td);
		pw_impl_node_set_implementation(data.dummy_node, &td->iface);
		pw_impl_node_register(data.dummy_node, NULL);
	}

	data.timer = pw_loop_add_timer(pw_main_loop_get_loop(data.loop), on_timer, &data);
	schedule_timer(&data, 2); /* duck at t=2s */

	printf("Playing 440 Hz tone (Music role).\n");
	printf("  t=2s : duck to 20%% over 1 s\n");
	printf("  t=5s : unduck over 1 s\n");
	printf("  t=7s : exit  (Ctrl+C to quit early)\n\n");

	pw_main_loop_run(data.loop);

done:
	if (data.dummy_node)
		pw_impl_node_destroy(data.dummy_node);
	if (data.handle)
		pw_duck_handle_destroy(data.handle);
	if (data.stream)
		pw_stream_destroy(data.stream);
	if (data.core)
		pw_core_disconnect(data.core);
	if (data.duck_module)
		pw_impl_module_destroy(data.duck_module);
	if (data.context)
		pw_context_destroy(data.context);
	if (data.loop)
		pw_main_loop_destroy(data.loop);
	pw_deinit();

	return res < 0 ? 1 : 0;
}
