#include "nitrostream.h"
#include "nitromusic.h"
#include <nds.h>
#include <stdlib.h>
#include <time.h>

#define RING_FRAMES		65536	// 2 seconds, must be a power of 2
#define PREFILL_FRAMES	32768
#define UPDATE_FRAMES	1100	// Per call: twice what is played in one frame, to be able to catch up

static s16 *ring = NULL;
static volatile u32 written = 0;	// Only changed by nitroStreamUpdate()
static volatile u32 played = 0;		// Only changed by the stream callback
static volatile u32 delay = 0;
static volatile bool active = false;
static bool playing = false;
static mm_stream stream;

static mm_word streamCallback(mm_word length, mm_addr dest, mm_stream_formats format) {
	s16 *out = (s16 *)dest;
	u32 pos = played;
	u32 available = written - pos;
	for (mm_word i = 0; i < length; i++) {
		if (delay || !available) {
			if (delay) delay = delay - 1;
			*out++ = 0;
			*out++ = 0;
			continue;
		}
		const s16 *in = ring + (pos & (RING_FRAMES - 1)) * 2;
		*out++ = in[0];
		*out++ = in[1];
		pos++;
		available--;
	}
	played = pos;
	return length;
}

static void fill(u32 frames) {
	const u32 space = RING_FRAMES - (written - played);
	if (frames > space) frames = space;
	while (frames) {
		const u32 start = written & (RING_FRAMES - 1);
		u32 run = RING_FRAMES - start;
		if (run > frames) run = frames;
		nitroMusicRender(ring + start * 2, run);
		written = written + run;
		frames -= run;
	}
}

bool nitroStreamLoad(const char *path) {
	nitroStreamFree();
	if (!nitroMusicLoad(path)) return false;
	ring = (s16 *)malloc(RING_FRAMES * 2 * sizeof(s16));
	if (!ring) {
		nitroMusicFree();
		return false;
	}
	// The randomized parts are different every time
	nitroMusicRestart((u32)time(NULL) * 2654435761u + REG_VCOUNT);
	written = played = delay = 0;
	fill(PREFILL_FRAMES);
	stream.sampling_rate = NITROMUSIC_RATE;
	stream.buffer_length = 0x1000;
	stream.callback = streamCallback;
	stream.format = MM_STREAM_16BIT_STEREO;
	stream.timer = MM_TIMER0;
	stream.manual = false;
	active = true;
	return true;
}

bool nitroStreamLoaded(void) { return active; }

void nitroStreamBegin(void) {
	if (!active || playing) return;
	playing = true;
	mmStreamOpen(&stream);
}

void nitroStreamEnd(void) {
	if (!playing) return;
	mmStreamClose();
	playing = false;
}

void nitroStreamFree(void) {
	nitroStreamEnd();
	active = false; // From here on, nitroStreamUpdate() in an interrupt does nothing
	free(ring);
	ring = NULL;
	nitroMusicFree();
}

void nitroStreamUpdate(void) {
	if (active) fill(UPDATE_FRAMES);
}

void nitroStreamSetDelay(u32 frames) { delay = frames; }
