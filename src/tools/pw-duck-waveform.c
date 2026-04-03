/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * pw-duck-waveform: records the duck/unduck volume ramp and writes a WAV
 * file + ASCII waveform to the terminal.  No PipeWire daemon required.
 *
 * Timeline:
 *   t=0    : duck("Music", 0.2, 800 ms)   — volume ramps down
 *   t=1000 : unduck("Music", 800 ms)      — volume ramps back up
 *   t=2000 : done
 *
 * Output:
 *   duck-waveform.wav  — 44100 Hz mono S16 sine wave with duck applied
 *   Terminal ASCII chart showing volume over time
 *
 * Build + run:
 *   ninja -C build src/tools/pw-duck-waveform
 *   PIPEWIRE_MODULE_DIR=./build/src/modules ./build/src/tools/pw-duck-waveform
 */

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>

#include <spa/param/props.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/node/node.h>
#include <spa/node/utils.h>
#include <spa/utils/string.h>
#include <spa/utils/defs.h>

#include <pipewire/pipewire.h>
#include <pipewire/main-loop.h>
#include <pipewire/keys.h>
#include <pipewire/impl.h>
#include <pipewire/private.h>

/* ------------------------------------------------------------------ */
/* Duck module public API (linked via link_with) */

struct pw_duck_manager;
struct pw_duck_handle;

SPA_EXPORT struct pw_duck_manager *pw_duck_manager_from_module(struct pw_impl_module *m);
typedef void (*pw_duck_complete_fn)(void *data, struct pw_duck_handle *handle,
		const char *target_role, bool is_duck);
SPA_EXPORT struct pw_duck_handle  *pw_duck_manager_create_handle(struct pw_duck_manager *mgr,
                                       pw_duck_complete_fn complete_fn, void *complete_data);
SPA_EXPORT void                    pw_duck_handle_destroy(struct pw_duck_handle *h);
SPA_EXPORT int                     pw_duck_handle_duck(struct pw_duck_handle *h,
                                       const char *role, float level, uint32_t ms);
SPA_EXPORT int                     pw_duck_handle_unduck(struct pw_duck_handle *h,
                                       const char *role, uint32_t ms);

/* ------------------------------------------------------------------ */
/* Minimal mock SPA node (mirrors test-role-ducking.c) */

#define MAX_CHANNELS 8

struct test_node_ud {
	struct spa_node      iface;
	struct spa_hook_list hooks;
	float                volume;                /* scalar SPA_PROP_volume */
	float                volumes[MAX_CHANNELS]; /* SPA_PROP_channelVolumes (kept for compat) */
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
					ud->volumes, MAX_CHANNELS);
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
/* Harness */

struct harness {
	struct pw_main_loop   *loop;
	struct pw_context     *context;
	struct pw_impl_module *duck_module;
	struct pw_duck_manager *mgr;
};

static int harness_setup(struct harness *h)
{
	pw_init(NULL, NULL);

	h->loop = pw_main_loop_new(NULL);
	if (!h->loop)
		return -errno;

	h->context = pw_context_new(pw_main_loop_get_loop(h->loop), NULL, 0);
	if (!h->context)
		return -errno;

	h->duck_module = pw_context_load_module(h->context,
			"libpipewire-module-role-ducking", NULL, NULL);
	if (!h->duck_module) {
		fprintf(stderr, "failed to load module-role-ducking\n");
		fprintf(stderr, "hint: PIPEWIRE_MODULE_DIR=./build/src/modules\n");
		return -ENOENT;
	}

	h->mgr = pw_duck_manager_from_module(h->duck_module);
	return 0;
}

static void harness_teardown(struct harness *h)
{
	if (h->duck_module)
		pw_impl_module_destroy(h->duck_module);
	if (h->context)
		pw_context_destroy(h->context);
	if (h->loop)
		pw_main_loop_destroy(h->loop);
	pw_deinit();
}

static struct pw_impl_node *create_node(struct harness *h,
		const char *role, float init_vol,
		struct test_node_ud **ud_out)
{
	struct pw_impl_node *node;
	struct pw_properties *props;
	struct test_node_ud *ud;
	uint8_t buf[256];
	struct spa_pod_builder b;
	struct spa_pod_frame f[1];

	props = pw_properties_new(
			PW_KEY_MEDIA_CLASS, "Stream/Output/Audio",
			PW_KEY_MEDIA_ROLE, role,
			NULL);
	if (!props)
		return NULL;

	node = pw_context_create_node(h->context, props, sizeof(*ud));
	if (!node)
		return NULL;

	ud = pw_impl_node_get_user_data(node);
	memset(ud, 0, sizeof(*ud));
	spa_hook_list_init(&ud->hooks);
	ud->volume     = 1.0f;
	ud->n_channels = 1;
	ud->volumes[0] = init_vol;

	ud->iface.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE,
			&tnode_methods, ud);

	pw_impl_node_set_implementation(node, &ud->iface);

	spa_pod_builder_init(&b, buf, sizeof(buf));
	spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b, SPA_PROP_channelVolumes,
			SPA_POD_Array(sizeof(float), SPA_TYPE_Float, 1, &init_vol), 0);
	pw_impl_node_set_param(node, SPA_PARAM_Props, 0,
			spa_pod_builder_pop(&b, &f[0]));

	pw_impl_node_register(node, NULL);

	if (ud_out)
		*ud_out = ud;
	return node;
}

/* ------------------------------------------------------------------ */
/* Volume history */

#define MAX_STEPS 400

static float vol_at[MAX_STEPS];
static int   n_steps = 0;

/* iterate the loop for `ms` milliseconds, recording volume every step */
static void run_ms(struct harness *h, int ms, struct test_node_ud *ud)
{
	struct pw_loop *loop = pw_main_loop_get_loop(h->loop);
	int steps = ms / 10; /* 10 ms per step */
	int i;

	pw_loop_enter(loop);
	for (i = 0; i < steps && n_steps < MAX_STEPS; i++) {
		pw_loop_iterate(loop, 10);
		if (n_steps < MAX_STEPS)
			vol_at[n_steps++] = ud->volume;
	}
	pw_loop_leave(loop);
}

/* ------------------------------------------------------------------ */
/* WAV writer */

static void write_le16(FILE *f, uint16_t v)
{
	uint8_t b[2] = { (uint8_t)(v & 0xff), (uint8_t)(v >> 8) };
	fwrite(b, 1, 2, f);
}

static void write_le32(FILE *f, uint32_t v)
{
	uint8_t b[4] = {
		(uint8_t)(v & 0xff), (uint8_t)((v >> 8) & 0xff),
		(uint8_t)((v >> 16) & 0xff), (uint8_t)(v >> 24)
	};
	fwrite(b, 1, 4, f);
}

#define SAMPLE_RATE  44100
#define FREQ_HZ      440.0f
#define STEP_SAMPLES (SAMPLE_RATE / 100) /* 10 ms worth of samples */

static void write_wav(const char *path)
{
	FILE *f;
	int n_audio_samples = n_steps * STEP_SAMPLES;
	uint32_t data_bytes = (uint32_t)n_audio_samples * 2; /* 16-bit mono */
	double acc = 0.0;
	int step, i;

	f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
		return;
	}

	/* RIFF header */
	fwrite("RIFF", 1, 4, f);
	write_le32(f, 36 + data_bytes);
	fwrite("WAVE", 1, 4, f);

	/* fmt chunk */
	fwrite("fmt ", 1, 4, f);
	write_le32(f, 16);         /* chunk size */
	write_le16(f, 1);          /* PCM */
	write_le16(f, 1);          /* mono */
	write_le32(f, SAMPLE_RATE);
	write_le32(f, SAMPLE_RATE * 2); /* byte rate */
	write_le16(f, 2);          /* block align */
	write_le16(f, 16);         /* bits per sample */

	/* data chunk */
	fwrite("data", 1, 4, f);
	write_le32(f, data_bytes);

	for (step = 0; step < n_steps; step++) {
		float vol = vol_at[step];
		for (i = 0; i < STEP_SAMPLES; i++) {
			float s = sinf((float)acc) * vol;
			int16_t pcm = (int16_t)(s * 32767.0f);
			uint8_t b[2] = { (uint8_t)(pcm & 0xff), (uint8_t)((pcm >> 8) & 0xff) };
			fwrite(b, 1, 2, f);
			acc += 2.0 * M_PI * FREQ_HZ / SAMPLE_RATE;
			if (acc >= 2.0 * M_PI) acc -= 2.0 * M_PI;
		}
	}

	fclose(f);
}

/* ------------------------------------------------------------------ */
/* ASCII chart */

#define CHART_WIDTH 60
#define CHART_HEIGHT 20

static void print_ascii_chart(void)
{
	int row, col;
	/* subsample vol_at into CHART_WIDTH buckets */
	float sampled[CHART_WIDTH];

	for (col = 0; col < CHART_WIDTH; col++) {
		int idx = (int)((float)col / CHART_WIDTH * n_steps + 0.5f);
		if (idx >= n_steps) idx = n_steps - 1;
		sampled[col] = vol_at[idx];
	}

	float total_s = (float)n_steps * 0.01f;

	printf("\nVolume over time (%.2f s total):\n\n", total_s);
	printf("1.0 +");
	for (col = 0; col < CHART_WIDTH; col++) putchar('-');
	printf("+\n");

	for (row = CHART_HEIGHT - 1; row >= 0; row--) {
		float threshold = (float)row / CHART_HEIGHT;

		if (row == CHART_HEIGHT - 1)
			printf("    |");
		else if (row == 0)
			printf("0.0 |");
		else
			printf("    |");

		for (col = 0; col < CHART_WIDTH; col++) {
			float v = sampled[col];
			float next_thresh = (float)(row + 1) / CHART_HEIGHT;
			/* clamp 1.0 into the top row */
			if (row == CHART_HEIGHT - 1) next_thresh = 1.001f;
			if (v >= threshold && v < next_thresh)
				putchar('*');
			else
				putchar(' ');
		}

		printf("|\n");
	}

	printf("    +");
	for (col = 0; col < CHART_WIDTH; col++) putchar('-');
	printf("+\n");

	/* time axis */
	printf("     0");
	{
		char mid[16], end[16];
		int mid_col = CHART_WIDTH / 2;
		snprintf(mid, sizeof(mid), "%.1fs", total_s / 2);
		snprintf(end, sizeof(end), "%.1fs", total_s);
		printf("%*s%s%*s%s\n\n",
				mid_col - 1, "", mid,
				CHART_WIDTH / 2 - (int)strlen(mid) - 1, "", end);
	}
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
	struct harness h = { 0 };
	struct pw_impl_node *node;
	struct test_node_ud *ud;
	struct pw_duck_handle *handle;
	const char *wav_path = "duck-waveform.wav";
	int res;

	(void)argc; (void)argv;

	res = harness_setup(&h);
	if (res < 0)
		goto done;

	handle = pw_duck_manager_create_handle(h.mgr, NULL, NULL);
	if (!handle) { res = -ENOMEM; goto done; }

	node = create_node(&h, "Music", 1.0f, &ud);
	if (!node) { res = -ENOMEM; goto done; }

	/* ---- timeline ---- */

	/* 200 ms unducked plateau at the start */
	run_ms(&h, 200, ud);

	printf("duck → 0.2 over 800 ms\n");
	pw_duck_handle_duck(handle, "Music", 0.2f, 800);
	run_ms(&h, 1000, ud); /* ramp (800ms) + 200ms plateau */

	printf("unduck over 800 ms\n");
	pw_duck_handle_unduck(handle, "Music", 800);
	run_ms(&h, 1000, ud); /* ramp (800ms) + 200ms plateau */

	printf("done — %d samples captured (%.2f s)\n\n",
			n_steps, (float)n_steps * 0.01f);

	/* ---- output ---- */
	print_ascii_chart();

	write_wav(wav_path);
	printf("WAV written: %s  (%d Hz, mono, %.2f s)\n",
			wav_path, SAMPLE_RATE, (float)n_steps * 0.01f);
	printf("Play with:  pw-play %s\n\n", wav_path);

	pw_impl_node_destroy(node);
	pw_duck_handle_destroy(handle);

done:
	harness_teardown(&h);
	return res < 0 ? 1 : 0;
}
