/* Spa */
/* SPDX-FileCopyrightText: Copyright © 2026 */
/* SPDX-License-Identifier: MIT */

/*
 * Test for commit 8fcae5f63:
 * "audioconvert: allow volume ramp properties to be updated mid-ramp"
 *
 * Previously, sending new ramp parameters while a ramp was in progress was
 * silently ignored — the case handler logged an error and called `break`,
 * leaving the active sequence untouched.
 *
 * After the fix the active ramp is interrupted:
 *   get_current_ramp_volume() scans the in-progress spa_pod_sequence up to
 *   vol_ramp_offset and returns the last committed volume, which becomes
 *   prev_volume for the freshly generated ramp.
 *
 * Test scenario (merge/output direction so every process() flushes output)
 * -------------------------------------------------------------------------
 * The node's default volume is 1.0.
 *
 *   1. Set ramp  volume=0.0, RAMP_SAMPLES=1000, step=100.
 *      → sequence generated: 1.0 → 0.0 in 11 steps of 100 samples each.
 *
 *   2. process(INIT_SAMPLES=500):
 *      vol_ramp_offset advances by 500.
 *      The sequence entry at/before offset 500 carries volume 0.5.
 *      Output samples ≈ scaling from 1.0 down toward 0.5.
 *
 *   3. process(INIT_SAMPLES=500) again:
 *      vol_ramp_offset advances by another 500 (total 1000 = end of ramp).
 *      Now vol_ramp_offset should be exactly at the final entry (vol=0.0).
 *      After this process the ramp sequence might be freed (offset >= ramp end).
 *
 *      Actually we want to interrupt mid-ramp, so we interrupt BEFORE it finishes.
 *      Use only ONE process(INIT_SAMPLES) call to reach offset 500, then interrupt.
 *
 * Revised scenario:
 *   1. Set ramp  volume=0.0, RAMP_SAMPLES=1000, step=100.
 *   2. process(INIT_SAMPLES=500) → vol_ramp_offset == 500, seq vol at 500 == 0.5.
 *   3. Interrupt: set_ramp_props(volume=1.0, same RAMP_SAMPLES/step).
 *      New code:  prev_volume = 0.5 (from sequence), ramp 0.5→1.0 generated.
 *      Old code:  params ignored, original 1.0→0.0 ramp continues.
 *   4. process(BLOCK=100):
 *      New code: first entry of new sequence (offset 0) = 0.5  → output ≈ 0.5.
 *      Old code: original entry at current offset (500) = 0.5  → output ≈ 0.5.
 *      (Both paths give ~0.5 here — not yet distinguishable.)
 *   5. process(BLOCK=100):
 *      New code: entry at offset 100 = 0.5 + 0.5*(100/1000) = 0.55 → ≈ 0.55.
 *      Old code: entry at offset 600 = 1.0 - 1.0*(600/1000) = 0.40  → ≈ 0.40.
 *      Assert output ≈ 0.55.
 *
 * We use "convert.direction=output" (merge mode) so each process() call
 * immediately flushes the output buffer — out_data[0] always reflects the
 * first sample of THAT call.
 *
 * Input samples are all 1.0f, so output[i] == the volume coefficient applied
 * to sample i.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include <spa/utils/names.h>
#include <spa/utils/string.h>
#include <spa/support/plugin.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/param/audio/format-utils.h>
#include <spa/node/node.h>
#include <spa/node/io.h>
#include <spa/support/log-impl.h>

SPA_LOG_IMPL(logger);

#define RATE         48000
#define CHANNELS     2

#define RAMP_SAMPLES 1000
#define RAMP_STEP    100
#define INIT_SAMPLES 500
#define BLOCK        100

#define MAXBUF       ((RAMP_SAMPLES + BLOCK * 4) * CHANNELS)
#define MAXBUF_BYTES ((int)(MAXBUF * sizeof(float)))

#define VOL_EPS 0.06f   /* tolerance for fp comparison */

/* ------------------------------------------------------------------ */

struct context {
	struct spa_handle *handle;
	struct spa_node   *node;
};

struct tbuf {
	struct spa_buffer buf;
	struct spa_data   dat[1];
	struct spa_chunk  chk[1];
};

/* ------------------------------------------------------------------ */

static const struct spa_handle_factory *find_factory(const char *name)
{
	uint32_t idx = 0;
	const struct spa_handle_factory *f;
	while (spa_handle_factory_enum(&f, &idx) == 1)
		if (spa_streq(f->name, name))
			return f;
	return NULL;
}

static void setup_context(struct context *ctx)
{
	const struct spa_handle_factory *factory;
	struct spa_support support[1];
	struct spa_dict_item items[2];
	void *iface;

	logger.log.level = SPA_LOG_LEVEL_WARN;
	support[0] = SPA_SUPPORT_INIT(SPA_TYPE_INTERFACE_Log, &logger);

	factory = find_factory(SPA_NAME_AUDIO_CONVERT);
	spa_assert_se(factory != NULL);

	ctx->handle = calloc(1, spa_handle_factory_get_size(factory, NULL));
	spa_assert_se(ctx->handle != NULL);

	/*
	 * "convert.direction=output" → merge mode:
	 *   flush_out is always true so every process() call commits the output
	 *   buffer immediately.  out_data[0] reflects the first sample of that
	 *   specific call, making volume-level checks straightforward.
	 */
	items[0] = SPA_DICT_ITEM_INIT("clock.quantum-limit", "8192");
	items[1] = SPA_DICT_ITEM_INIT("convert.direction",   "output");
	spa_assert_se(spa_handle_factory_init(factory, ctx->handle,
			&SPA_DICT_INIT(items, 2), support, 1) >= 0);

	spa_assert_se(spa_handle_get_interface(ctx->handle,
			SPA_TYPE_INTERFACE_Node, &iface) >= 0);
	ctx->node = iface;
}

static void clean_context(struct context *ctx)
{
	spa_handle_clear(ctx->handle);
	free(ctx->handle);
}

static void setup_format(struct context *ctx)
{
	struct spa_audio_info_raw raw = {
		.format   = SPA_AUDIO_FORMAT_F32,
		.rate     = RATE,
		.channels = CHANNELS,
		.position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR },
	};
	uint8_t b[1024];
	struct spa_pod_builder pb;
	struct spa_pod *param, *fmt;
	int dir;

	for (dir = SPA_DIRECTION_INPUT; dir <= SPA_DIRECTION_OUTPUT; dir++) {
		spa_pod_builder_init(&pb, b, sizeof(b));
		param = spa_pod_builder_add_object(&pb,
			SPA_TYPE_OBJECT_ParamPortConfig, SPA_PARAM_PortConfig,
			SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(dir),
			SPA_PARAM_PORT_CONFIG_mode,
				SPA_POD_Id(SPA_PARAM_PORT_CONFIG_MODE_convert));
		spa_assert_se(spa_node_set_param(ctx->node,
				SPA_PARAM_PortConfig, 0, param) == 0);

		spa_pod_builder_init(&pb, b, sizeof(b));
		fmt = spa_format_audio_raw_build(&pb, SPA_PARAM_Format, &raw);
		spa_assert_se(spa_node_port_set_param(ctx->node, dir, 0,
				SPA_PARAM_Format, 0, fmt) == 0);
	}
}

static void init_tbuf(struct tbuf *tb, void *data, int maxsize, int flags)
{
	spa_zero(*tb);
	tb->buf.n_datas = 1;
	tb->buf.datas   = tb->dat;
	tb->dat[0].type      = SPA_DATA_MemPtr;
	tb->dat[0].flags     = flags;
	tb->dat[0].fd        = -1;
	tb->dat[0].maxsize   = maxsize;
	tb->dat[0].data      = data;
	tb->dat[0].chunk     = tb->chk;
}

static int set_ramp(struct context *ctx, float vol, int samples, int step)
{
	uint8_t b[1024];
	struct spa_pod_builder pb;
	struct spa_pod *props;

	spa_pod_builder_init(&pb, b, sizeof(b));
	props = spa_pod_builder_add_object(&pb,
		SPA_TYPE_OBJECT_Props, 0,
		SPA_PROP_volume,                SPA_POD_Float(vol),
		SPA_PROP_volumeRampSamples,     SPA_POD_Int(samples),
		SPA_PROP_volumeRampStepSamples, SPA_POD_Int(step),
		SPA_PROP_volumeRampScale,
			SPA_POD_Id(SPA_AUDIO_VOLUME_RAMP_LINEAR));
	return spa_node_set_param(ctx->node, SPA_PARAM_Props, 0, props);
}

/*
 * Process n_samples through the node.
 * out_data[0] will contain the first sample after return.
 */
static int process_n(struct context *ctx,
		struct tbuf *in_tb,  struct spa_io_buffers *in_io,
		struct tbuf *out_tb, struct spa_io_buffers *out_io,
		uint32_t n_samples)
{
	(void)out_tb;

	in_tb->dat[0].chunk->offset = 0;
	in_tb->dat[0].chunk->size   = n_samples * CHANNELS * sizeof(float);
	in_io->status    = SPA_STATUS_HAVE_DATA;
	in_io->buffer_id = 0;

	out_io->status = SPA_STATUS_NEED_DATA;
	/* keep buffer_id so node re-queues it */

	return spa_node_process(ctx->node);
}

/* ------------------------------------------------------------------ */

static int test_mid_ramp_update(struct context *ctx)
{
	float in_data[MAXBUF], out_data[MAXBUF];
	struct tbuf in_tb, out_tb;
	struct spa_buffer *in_bufs[1], *out_bufs[1];
	struct spa_io_buffers in_io, out_io;
	struct spa_command cmd;
	int res;
	float block1_vol, block2_vol;

	for (int i = 0; i < MAXBUF; i++)
		in_data[i] = 1.0f;
	memset(out_data, 0, sizeof(out_data));

	init_tbuf(&in_tb,  in_data,  MAXBUF_BYTES, SPA_DATA_FLAG_READABLE);
	init_tbuf(&out_tb, out_data, MAXBUF_BYTES, SPA_DATA_FLAG_READWRITE);
	in_bufs[0]  = &in_tb.buf;
	out_bufs[0] = &out_tb.buf;

	spa_assert_se(spa_node_port_use_buffers(ctx->node,
			SPA_DIRECTION_INPUT,  0, 0, in_bufs,  1) == 0);
	spa_assert_se(spa_node_port_use_buffers(ctx->node,
			SPA_DIRECTION_OUTPUT, 0, 0, out_bufs, 1) == 0);

	spa_zero(in_io);
	spa_zero(out_io);
	spa_assert_se(spa_node_port_set_io(ctx->node, SPA_DIRECTION_INPUT, 0,
			SPA_IO_Buffers, &in_io, sizeof(in_io)) == 0);
	spa_assert_se(spa_node_port_set_io(ctx->node, SPA_DIRECTION_OUTPUT, 0,
			SPA_IO_Buffers, &out_io, sizeof(out_io)) == 0);

	cmd = SPA_NODE_COMMAND_INIT(SPA_NODE_COMMAND_Start);
	spa_assert_se(spa_node_send_command(ctx->node, &cmd) == 0);

	/*
	 * Step 1 – start ramp 1.0 → 0.0 (default volume is 1.0).
	 */
	res = set_ramp(ctx, 0.0f, RAMP_SAMPLES, RAMP_STEP);
	spa_assert_se(res >= 0);
	fprintf(stderr, "[1] ramp started: 1.0 -> 0.0  (%d samples, step %d)\n",
			RAMP_SAMPLES, RAMP_STEP);

	/*
	 * Step 2 – advance the ramp halfway.
	 *
	 * After INIT_SAMPLES=500 samples vol_ramp_offset == 500.
	 * The sequence entry at offset 500 has volume 0.5.
	 */
	res = process_n(ctx, &in_tb, &in_io, &out_tb, &out_io, INIT_SAMPLES);
	spa_assert_se(res >= 0);
	fprintf(stderr, "[2] processed %d samples (half-ramp)\n", INIT_SAMPLES);

	/*
	 * Step 3 – interrupt with a reverse ramp (target 1.0).
	 *
	 * With the fix:
	 *   get_current_ramp_volume() scans the active sequence up to offset 500
	 *   and returns 0.5.  prev_volume = 0.5, new sequence 0.5 → 1.0.
	 *
	 * Without the fix:
	 *   set_param is ignored; original 1.0→0.0 ramp continues.
	 */
	res = set_ramp(ctx, 1.0f, RAMP_SAMPLES, RAMP_STEP);
	spa_assert_se(res >= 0);
	fprintf(stderr, "[3] interrupted ramp → new ramp should be 0.5 -> 1.0\n");

	/*
	 * Step 4 – first block after interrupt.
	 *
	 * New code: new sequence entry at offset 0 = 0.5.
	 * Old code: original sequence entry still at offset 500 = 0.5.
	 * Both give ≈ 0.50 — not yet distinguishable.
	 */
	memset(out_data, 0, sizeof(out_data));
	res = process_n(ctx, &in_tb, &in_io, &out_tb, &out_io, BLOCK);
	spa_assert_se(res >= 0);
	block1_vol = out_data[0];
	fprintf(stderr, "[4] block1 out[0] = %.4f  (expected ~0.50)\n", block1_vol);
	spa_assert_se(fabsf(block1_vol - 0.50f) < VOL_EPS);

	/*
	 * Step 5 – second block after interrupt.
	 *
	 * New code: new sequence entry at offset RAMP_STEP (100):
	 *   vol = 0.5 + (1.0-0.5) * 100/1000 = 0.55  → output ≈ 0.55.
	 *
	 * Old code: original sequence entry at offset 500+100=600:
	 *   vol = 1.0 - 1.0 * 600/1000 = 0.40          → output ≈ 0.40.
	 */
	memset(out_data, 0, sizeof(out_data));
	res = process_n(ctx, &in_tb, &in_io, &out_tb, &out_io, BLOCK);
	spa_assert_se(res >= 0);
	block2_vol = out_data[0];
	fprintf(stderr, "[5] block2 out[0] = %.4f  (expected ~0.55, old-code ~0.40)\n",
			block2_vol);
	spa_assert_se(fabsf(block2_vol - 0.55f) < VOL_EPS);

	return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
	struct context ctx;

	(void)argc; (void)argv;

	spa_zero(ctx);
	setup_context(&ctx);
	setup_format(&ctx);
	test_mid_ramp_update(&ctx);
	clean_context(&ctx);

	fprintf(stderr, "PASS\n");
	return 0;
}
