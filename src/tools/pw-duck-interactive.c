/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * pw-duck-interactive: Audible, interactive demonstration of role-based ducking.
 *
 * Plays a 440 Hz sine wave at "Music" role.
 * You can interactively press keys to duck and unduck.
 *
 * Run from the build directory:
 *   PIPEWIRE_MODULE_DIR=./src/modules ./pw-duck-interactive
 */

#include "config.h"

#include <stdio.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>

#include <sys/time.h>

#include <spa/param/props.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/defs.h>

#include <pipewire/pipewire.h>
#include <pipewire/impl.h>

/* ------------------------------------------------------------------ */
/* Public API from module-role-ducking (symbols available via link_with) */

struct pw_duck_manager;
struct pw_duck_handle;

SPA_EXPORT struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *module);
SPA_EXPORT struct pw_duck_handle  *pw_duck_manager_create_handle(struct pw_duck_manager *mgr);
SPA_EXPORT void                    pw_duck_handle_destroy(struct pw_duck_handle *handle);
SPA_EXPORT int                     pw_duck_handle_duck(struct pw_duck_handle *handle,
                                       const char *target_role, float level, uint32_t duration_ms);

enum pw_duck_state {
	PW_DUCK_STATE_UNDUCKED = 0,
	PW_DUCK_STATE_DUCKING,
	PW_DUCK_STATE_DUCKED,
	PW_DUCK_STATE_UNDUCKING,
};

SPA_EXPORT int                     pw_duck_handle_unduck(struct pw_duck_handle *handle,
                                       const char *target_role, uint32_t duration_ms);
SPA_EXPORT float                   pw_duck_manager_get_level(struct pw_duck_manager *mgr,
                                       const char *target_role);
SPA_EXPORT enum pw_duck_state      pw_duck_manager_get_state(struct pw_duck_manager *mgr,
                                       const char *target_role);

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
	struct pw_duck_handle  *handle_2;

	struct spa_source      *io_source;
	struct spa_source      *draw_timer;
	struct spa_hook         core_listener;
	int                     sync_seq;

	enum pw_duck_state      prev_state;
	float                   prev_level;

	bool                    h1_duck_active;
	bool                    h1_duck_pending;
	bool                    h1_unduck_pending;
	bool                    h2_duck_active;
	bool                    h2_duck_pending;
	bool                    h2_unduck_pending;
	bool                    prev_h1_duck_active;
	bool                    prev_h2_duck_active;
	struct timeval          h1_request_time;
	struct timeval          h2_request_time;

	/* configurable via command-line options */
	float                   h1_level;
	uint32_t                h1_duration_ms;
	float                   h2_level;
	uint32_t                h2_duration_ms;
	uint32_t                interval_ms;

	struct termios          orig_termios;
	bool                    termios_set;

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

static void reset_terminal(struct data *d)
{
	if (d->termios_set) {
		tcsetattr(STDIN_FILENO, TCSANOW, &d->orig_termios);
		d->termios_set = false;
	}
}

static uint64_t elapsed_ms(const struct timeval *start)
{
	struct timeval now;
	gettimeofday(&now, NULL);
	int64_t diff = (int64_t)(now.tv_sec - start->tv_sec) * 1000LL +
	               (int64_t)(now.tv_usec - start->tv_usec) / 1000LL;
	return (uint64_t)(diff < 0 ? 0 : diff);
}

static void draw_timer_cb(void *userdata, uint64_t expirations)
{
	struct data *data = userdata;
	float level = pw_duck_manager_get_level(data->mgr, "Music");
	enum pw_duck_state state = pw_duck_manager_get_state(data->mgr, "Music");
	int bars = (int)(level * 40.0f);

	(void)expirations;

	if (state != data->prev_state) {
		char h1 = data->h1_duck_active ? '#' : ' ';
		char h2 = data->h2_duck_active ? '*' : ' ';
		if (state == PW_DUCK_STATE_DUCKING)
			printf(">> H1[%c] H2[%c] Ducking ramp started...\n", h1, h2);
		else if (state == PW_DUCK_STATE_UNDUCKING)
			printf(">> H1[%c] H2[%c] Unducking ramp started...\n", h1, h2);
		data->prev_state = state;
	}

	/* Per-handle time-based completion: each handle fires when its own
	 * duration has elapsed since the request, independent of the other handle. */
	if (data->h1_duck_pending &&
	    elapsed_ms(&data->h1_request_time) >= data->h1_duration_ms) {
		printf(">> H1[#] Ducking ramp completed! [%lums]\n",
			(unsigned long)elapsed_ms(&data->h1_request_time));
		data->h1_duck_pending = false;
	}
	if (data->h2_duck_pending &&
	    elapsed_ms(&data->h2_request_time) >= data->h2_duration_ms) {
		printf(">> H2[*] Ducking ramp completed! [%lums]\n",
			(unsigned long)elapsed_ms(&data->h2_request_time));
		data->h2_duck_pending = false;
	}
	if (data->h1_unduck_pending &&
	    elapsed_ms(&data->h1_request_time) >= data->h1_duration_ms) {
		bool still_ducked = data->h2_duck_active && !data->h2_unduck_pending;
		printf(">> H1[ ] Unducking ramp completed!%s [%lums]\n",
			still_ducked ? " (still ducked by H2)" : "",
			(unsigned long)elapsed_ms(&data->h1_request_time));
		data->h1_unduck_pending = false;
		data->h1_duck_active = false;
	}
	if (data->h2_unduck_pending &&
	    elapsed_ms(&data->h2_request_time) >= data->h2_duration_ms) {
		bool still_ducked = data->h1_duck_active && !data->h1_unduck_pending;
		printf(">> H2[ ] Unducking ramp completed!%s [%lums]\n",
			still_ducked ? " (still ducked by H1)" : "",
			(unsigned long)elapsed_ms(&data->h2_request_time));
		data->h2_unduck_pending = false;
		data->h2_duck_active = false;
	}

	bool active_changed = (data->h1_duck_active != data->prev_h1_duck_active ||
	                       data->h2_duck_active != data->prev_h2_duck_active);
	if (level != data->prev_level || active_changed) {
		data->prev_level = level;
		data->prev_h1_duck_active = data->h1_duck_active;
		data->prev_h2_duck_active = data->h2_duck_active;
		bool idle = !data->h1_duck_active && !data->h2_duck_active;
		char h1 = data->h1_duck_active ? '#' : ' ';
		char h2 = data->h2_duck_active ? '*' : ' ';
		char fill_ch;
		if (idle)
			fill_ch = '-';
		else if (data->h1_duck_active && data->h2_duck_active)
			fill_ch = (data->h2_level <= data->h1_level) ? '*' : '#';
		else if (data->h2_duck_active)
			fill_ch = '*';
		else
			fill_ch = '#';
		printf(" H1[%c] H2[%c]  Volume: [", h1, h2);
		for (int i = 0; i < 40; i++)
			putchar(i < bars ? fill_ch : ' ');
		printf("] %5.1f%%\n", level * 100.0f);
		fflush(stdout);
	}
}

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
	if (!b)
		return;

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

static void on_stdin_event(void *userdata, int fd, uint32_t mask)
{
	struct data *data = userdata;
	char ch;

	if (mask & SPA_IO_IN) {
		if (read(fd, &ch, 1) > 0) {
			if (ch == 'q' || ch == 'Q' || ch == 27) {
				printf(">> Quit requested. Exiting...\n");
				pw_main_loop_quit(data->loop);
			} else if (ch == 'd') {
				int res = pw_duck_handle_duck(data->handle, "Music",
						data->h1_level, data->h1_duration_ms);
				if (res < 0)
					printf(">> H1[#] Duck rejected: %s\n", strerror(-res));
				else {
					data->h1_duck_active = true;
					data->h1_duck_pending = true;
					gettimeofday(&data->h1_request_time, NULL);
					printf(">> H1[#] Ducking started (target: %.0f%%, ramp: %ums)\n",
						data->h1_level * 100.0f, data->h1_duration_ms);
				}
			} else if (ch == 'u') {
				if (!data->h1_duck_active || data->h1_unduck_pending) {
					printf(">> H1[ ] Already unducked\n");
				} else {
					int res = pw_duck_handle_unduck(data->handle, "Music",
							data->h1_duration_ms);
					if (res < 0)
						printf(">> H1[#] Unduck rejected: %s\n", strerror(-res));
					else {
						data->h1_unduck_pending = true;
						gettimeofday(&data->h1_request_time, NULL);
						printf(">> H1[#] Unducking started (ramp: %ums)\n",
							data->h1_duration_ms);
					}
				}
			} else if (ch == 'D') {
				int res = pw_duck_handle_duck(data->handle_2, "Music",
						data->h2_level, data->h2_duration_ms);
				if (res < 0)
					printf(">> H2[*] Duck rejected: %s\n", strerror(-res));
				else {
					data->h2_duck_active = true;
					data->h2_duck_pending = true;
					gettimeofday(&data->h2_request_time, NULL);
					printf(">> H2[*] Ducking started (target: %.0f%%, ramp: %ums)\n",
						data->h2_level * 100.0f, data->h2_duration_ms);
				}
			} else if (ch == 'U') {
				if (!data->h2_duck_active || data->h2_unduck_pending) {
					printf(">> H2[ ] Already unducked\n");
				} else {
					int res = pw_duck_handle_unduck(data->handle_2, "Music",
							data->h2_duration_ms);
					if (res < 0)
						printf(">> H2[*] Unduck rejected: %s\n", strerror(-res));
					else {
						data->h2_unduck_pending = true;
						gettimeofday(&data->h2_request_time, NULL);
						printf(">> H2[*] Unducking started (ramp: %ums)\n",
							data->h2_duration_ms);
					}
				}
			}
		}
	}
	if (mask & (SPA_IO_ERR | SPA_IO_HUP)) {
		pw_main_loop_quit(data->loop);
	}
}

static void core_done_cb(void *userdata, uint32_t id, int seq)
{
	struct data *data = userdata;
	if (id == PW_ID_CORE && seq == data->sync_seq)
		pw_main_loop_quit(data->loop);
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.done = core_done_cb,
};

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

static void do_quit(void *userdata, int signal_number)
{
	struct data *data = userdata;
	pw_main_loop_quit(data->loop);
}

static void print_usage(const char *progname)
{
	fprintf(stderr,
		"Usage: %s [OPTIONS]\n"
		"\n"
		"Options:\n"
		"  --h1-level <0.0-1.0>   Handle 1 duck target level (default: 0.20)\n"
		"  --h1-duration <ms>     Handle 1 duck/unduck ramp duration (default: 1000)\n"
		"  --h2-level <0.0-1.0>   Handle 2 duck target level (default: 0.05)\n"
		"  --h2-duration <ms>     Handle 2 duck/unduck ramp duration (default: 500)\n"
		"  --interval <ms>        Display refresh interval in ms (default: 100)\n"
		"  -h, --help             Show this help\n",
		progname);
}

int main(int argc, char *argv[])
{
	struct data data = { 0 };
	const struct spa_pod *params[1];
	uint32_t n_params = 0;
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	int res = 0;
	struct termios raw;

	/* defaults */
	data.h1_level       = 0.20f;
	data.h1_duration_ms = 1000;
	data.h2_level       = 0.05f;
	data.h2_duration_ms = 500;
	data.interval_ms    = 100;

	static const struct option long_opts[] = {
		{ "h1-level",    required_argument, NULL, 'a' },
		{ "h1-duration", required_argument, NULL, 'b' },
		{ "h2-level",    required_argument, NULL, 'c' },
		{ "h2-duration", required_argument, NULL, 'e' },
		{ "interval",    required_argument, NULL, 'i' },
		{ "help",        no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 }
	};
	int opt;
	while ((opt = getopt_long(argc, argv, "h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'a': data.h1_level       = (float)atof(optarg); break;
		case 'b': data.h1_duration_ms = (uint32_t)atoi(optarg); break;
		case 'c': data.h2_level       = (float)atof(optarg); break;
		case 'e': data.h2_duration_ms = (uint32_t)atoi(optarg); break;
		case 'i': data.interval_ms    = (uint32_t)atoi(optarg); break;
		case 'h':
		default:
			print_usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	pw_init(&argc, &argv);

	data.loop = pw_main_loop_new(NULL);
	if (!data.loop) {
		fprintf(stderr, "failed to create main loop: %m\n");
		res = -errno; goto done;
	}

	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT,  do_quit, &data);
	pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGTERM, do_quit, &data);

	/* Set terminal to raw mode */
	if (tcgetattr(STDIN_FILENO, &data.orig_termios) == 0) {
		data.termios_set = true;
		raw = data.orig_termios;
		raw.c_lflag &= ~(ECHO | ICANON);
		raw.c_cc[VMIN] = 1;
		raw.c_cc[VTIME] = 0;
		tcsetattr(STDIN_FILENO, TCSANOW, &raw);
	}

	data.io_source = pw_loop_add_io(pw_main_loop_get_loop(data.loop),
			STDIN_FILENO, SPA_IO_IN | SPA_IO_ERR | SPA_IO_HUP, true,
			on_stdin_event, &data);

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

	data.mgr      = pw_duck_manager_from_module(data.duck_module);
	data.handle   = pw_duck_manager_create_handle(data.mgr);
	data.handle_2 = pw_duck_manager_create_handle(data.mgr);

	data.core = pw_context_connect(data.context, NULL, 0);
	if (!data.core) {
		fprintf(stderr, "failed to connect to PipeWire daemon: %m\n");
		res = -errno; goto done;
	}

	pw_core_add_listener(data.core, &data.core_listener, &core_events, &data);

	data.stream = pw_stream_new(data.core, "duck-interactive",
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

	/* 
	 * Bridge: Ducking module loaded locally expects locally registered Nodes.
	 * pw_stream's internal node is not exported locally. We create a dummy node
	 * with the "Music" role to satisfy the ducking module. When it receives
	 * volume param updates from the duck manager, it passes them to pw_stream.
	 */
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

	printf("===============================================\n");
	printf(" Interactive Ducking Demo (Role: Music)\n");
	printf("===============================================\n");
	printf(" Handle 1: level=%.0f%%  duration=%ums\n",
		data.h1_level * 100.0f, data.h1_duration_ms);
	printf(" Handle 2: level=%.0f%%  duration=%ums\n",
		data.h2_level * 100.0f, data.h2_duration_ms);
	printf(" Display interval: %ums\n", data.interval_ms);
	printf(" Keys: [d]/[u]=Handle 1, [D]/[U]=Handle 2(Shift), [q]=Quit\n\n");

	struct timespec tv = { .tv_sec = 0,
		.tv_nsec = (long)(data.interval_ms * SPA_NSEC_PER_MSEC) };
	data.draw_timer = pw_loop_add_timer(pw_main_loop_get_loop(data.loop), draw_timer_cb, &data);
	pw_loop_update_timer(pw_main_loop_get_loop(data.loop), data.draw_timer, &tv, &tv, false);

	pw_main_loop_run(data.loop);

done:
	reset_terminal(&data);

	if (data.draw_timer)
		pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), data.draw_timer);
	if (data.io_source)
		pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), data.io_source);

	if (data.handle) pw_duck_handle_destroy(data.handle);
	if (data.handle_2) pw_duck_handle_destroy(data.handle_2);

	/* 
	 * Ensure the stream param is fully reset to 1.0f on exit to prevent 
	 * the audio session manager from caching and restoring a low volume state.
	 */
	if (data.stream && data.core) {
		struct spa_pod_builder p_b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
		struct spa_pod_frame f[1];
		spa_pod_builder_push_object(&p_b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		spa_pod_builder_add(&p_b,
				SPA_PROP_volumeRampTime, SPA_POD_Int(0),
				SPA_PROP_volume, SPA_POD_Float(1.0f), 0);
		pw_stream_set_param(data.stream, SPA_PARAM_Props,
				spa_pod_builder_pop(&p_b, &f[0]));
		
		data.sync_seq = pw_core_sync(data.core, PW_ID_CORE, 0);
		pw_main_loop_run(data.loop); /* blocks until core_done_cb breaks the loop */
	}

	if (data.dummy_node)
		pw_impl_node_destroy(data.dummy_node);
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
