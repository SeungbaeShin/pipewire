#include <stdio.h>
#include <unistd.h>
#include <math.h>

#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/param/audio/raw.h>

#include <pipewire/pipewire.h>

#define DEFAULT_RATE		44100
#define DEFAULT_CHANNELS	2
#define M_PI_M2f (float)(M_PI + M_PI)

struct data {
	struct pw_main_loop *loop;
	struct pw_stream *stream;
	float accumulator;
	int count;
};

static void fill_f32(struct data *d, void *dest, int n_frames)
{
	float *dst = dest, val;
	int i, c;

	for (i = 0; i < n_frames; i++) {
		d->accumulator += M_PI_M2f * 440 / DEFAULT_RATE;
		if (d->accumulator >= M_PI_M2f)
			d->accumulator -= M_PI_M2f;

		val = sinf(d->accumulator); // Generates sine wave
		for (c = 0; c < DEFAULT_CHANNELS; c++)
			*dst++ = val * 0.5f; // reduced volume output
	}
}

static void set_volume_ramp(struct data *d, float target_volume, uint32_t ms)
{
	char buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *param;

	printf("Setting volume ramp to %f over %u ms\n", target_volume, ms);
	param = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
		SPA_PROP_volume, SPA_POD_Float(target_volume),
		SPA_PROP_volumeRampTime, SPA_POD_Int(ms),
		SPA_PROP_volumeRampStepTime, SPA_POD_Int(10), // 10ms step
		SPA_PROP_volumeRampScale, SPA_POD_Id(SPA_AUDIO_VOLUME_RAMP_LINEAR));

	pw_stream_set_param(d->stream, SPA_PARAM_Props, param);
}

static void on_process(void *userdata)
{
	struct data *data = userdata;
	struct pw_buffer *b;
	struct spa_buffer *buf;
	int n_frames, stride;
	uint8_t *p;

	if ((b = pw_stream_dequeue_buffer(data->stream)) == NULL)
		return;

	buf = b->buffer;
	if ((p = buf->datas[0].data) == NULL)
		return;

	stride = sizeof(float) * DEFAULT_CHANNELS;
	n_frames = buf->datas[0].maxsize / stride;
	if (b->requested)
		n_frames = SPA_MIN((int)b->requested, n_frames);

	fill_f32(data, p, n_frames);

	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = stride;
	buf->datas[0].chunk->size = n_frames * stride;

	pw_stream_queue_buffer(data->stream, b);

	// Implement simple delayed triggering of ramps for testing
	data->count += n_frames;

	// E.g., at 1s, trigger a 4-second ramp to 0.0
	// Then at 3s (mid-ramp), trigger a new 2-second ramp back to 1.0
	static int step = 0;
	if (step == 0 && data->count >= DEFAULT_RATE * 1) {
		set_volume_ramp(data, 0.0f, 4000); // 4 sec to 0.0
		step = 1;
	} else if (step == 1 && data->count >= DEFAULT_RATE * 3) {
		// Interrupt mid-ramp
		set_volume_ramp(data, 1.0f, 2000); // 2 sec ramp to back to 1.0
		step = 2;
	} else if (step == 2 && data->count >= DEFAULT_RATE * 6) {
		pw_main_loop_quit(data->loop);
	}
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

int main(int argc, char *argv[])
{
	struct data data = { 0, };
	const struct spa_pod *params[1];
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

	pw_init(&argc, &argv);

	data.loop = pw_main_loop_new(NULL);

	data.stream = pw_stream_new_simple(
			pw_main_loop_get_loop(data.loop),
			"audio-volume-ramp-test",
			pw_properties_new(
				PW_KEY_MEDIA_TYPE, "Audio",
				PW_KEY_MEDIA_CATEGORY, "Playback",
				PW_KEY_MEDIA_ROLE, "Test",
				NULL),
			&stream_events,
			&data);

	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
			&SPA_AUDIO_INFO_RAW_INIT(
				.format = SPA_AUDIO_FORMAT_F32,
				.channels = DEFAULT_CHANNELS,
				.rate = DEFAULT_RATE ));

	pw_stream_connect(data.stream,
			  PW_DIRECTION_OUTPUT,
			  PW_ID_ANY,
			  PW_STREAM_FLAG_AUTOCONNECT |
			  PW_STREAM_FLAG_MAP_BUFFERS,
			  params, 1);

	// Start at 1.0 initial volume
	set_volume_ramp(&data, 1.0f, 0);
	
	printf("Starting audio output...\n");

	pw_main_loop_run(data.loop);

	pw_stream_destroy(data.stream);
	pw_main_loop_destroy(data.loop);
	pw_deinit();
	
	printf("Done.\n");

	return 0;
}
