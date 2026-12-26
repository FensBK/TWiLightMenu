#include "nitromusic.h"
#include "nitromusic_tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ARM9
#define MIX_CODE __attribute__((target("arm"), noinline))
#else
#define MIX_CODE __attribute__((noinline))
#endif

#define MAX_TRACKS		16
#define MAX_CHANNELS	16
#define STACK_SIZE		3
#define AMPL_K			723
#define AMPL_THRESHOLD	(-AMPL_K * 128)
#define MIX_BLOCK		171	// Longest gap between two sequencer updates
#define MAX_COMMANDS	512	// Per track and tick, in case of a broken sequence

// Overall level, out of 256. Matches the mono music files played by maxmod.
#define OUTPUT_GAIN		230

struct Wave {
	int16_t *pcm;
	uint32_t loopStart;
	uint32_t total;
	uint16_t timer;
	uint8_t startDelay;
	bool loop;
};

struct NoteDef {
	uint16_t wave, archive;
	uint8_t baseKey, attack, decay, sustain, release, pan;
};

enum ChannelState : uint8_t { CH_NONE, CH_START, CH_ATTACK, CH_DECAY, CH_SUSTAIN, CH_RELEASE };
enum ChannelKind : uint8_t { KIND_PCM, KIND_PSG, KIND_NOISE };

// Things that changed, on a track or on a channel
enum { UPD_VOL = 1, UPD_PAN = 2, UPD_TIMER = 4, UPD_MOD = 8, UPD_LEN = 16 };

struct Track {
	bool used, ended, noteWait, tie, porta, compare;
	const uint8_t *pos;
	uint8_t updates;
	uint8_t stackPos;
	const uint8_t *stack[STACK_SIZE];
	bool stackIsLoop[STACK_SIZE];
	uint8_t loopCount[STACK_SIZE];
	int wait;
	uint16_t patch;
	uint8_t prio, portaKey, portaTime, vol, expr, bendRange;
	int8_t pan, bend, transpose;
	int16_t sweepPitch;
	uint8_t a, d, s, r;
	uint8_t modType, modSpeed, modDepth, modRange;
	uint16_t modDelay;
};

struct Channel {
	ChannelState state;
	ChannelKind kind;
	int8_t track;
	uint8_t prio, key, baseKey, updates;
	bool manualSweep, playing;
	int8_t pan, extPan;
	int16_t extAmpl, velocity, sweepPitch;
	int ampl, extTune, noteLength;
	uint32_t sweepLen, sweepCnt;
	uint8_t modType, modSpeed, modDepth, modRange;
	uint16_t modDelay, modDelayCnt, modCounter;
	uint8_t attack, sustain, duty;
	uint16_t decay, release, baseTimer, vol;
	const Wave *wave;

	// What the mixer needs
	uint32_t posn, step;		// 16.16 fixed point
	int32_t gainL, gainR;
	uint16_t noise;
	int16_t noiseOut;
	uint32_t startDelay;		// In the channel's own samples, 16.16
};

static struct {
	bool loaded;
	uint8_t *seq;
	uint32_t seqSize;
	uint8_t *bank;
	uint32_t bankSize;
	Wave *waves[4];
	uint32_t waveCount[4];
	int seqVol;
} song;

static Track tracks[MAX_TRACKS];
static Channel channels[MAX_CHANNELS];
static int16_t variables[32];
static uint16_t tempo;
static int tempoCount;
static int masterVol;
static uint32_t randomState;
static int samplesToUpdate;
static bool oddUpdate;
static int32_t mixBuffer[MIX_BLOCK * 2];

static inline uint32_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

//---------------------------------------------------------------------------
// Loading
//---------------------------------------------------------------------------

static void decodeAdpcm(int16_t *out, const uint8_t *in, uint32_t bytes) {
	int predicted = (int16_t)rd16(in);
	int index = rd16(in + 2) & 0x7F;
	if (index > 88) index = 88;
	in += 4;
	for (uint32_t i = 0; i < bytes * 2; i++) {
		const int nibble = (i & 1) ? in[i >> 1] >> 4 : in[i >> 1] & 15;
		const int step = kImaStep[index];
		int diff = step >> 3;
		if (nibble & 4) diff += step;
		if (nibble & 2) diff += step >> 1;
		if (nibble & 1) diff += step >> 2;
		predicted += (nibble & 8) ? -diff : diff;
		if (predicted < -0x8000) predicted = -0x8000;
		if (predicted > 0x7FFF) predicted = 0x7FFF;
		index += kImaIndex[nibble];
		if (index < 0) index = 0;
		if (index > 88) index = 88;
		out[i] = predicted;
	}
}

static bool loadWaves(int slot, const uint8_t *data, uint32_t size) {
	if (size < 0x3C || memcmp(data, "SWAR", 4)) return false;
	const uint32_t count = rd32(data + 0x38);
	if (count > 1024 || 0x3C + count * 4 > size) return false;
	song.waves[slot] = (Wave *)calloc(count ? count : 1, sizeof(Wave));
	if (!song.waves[slot]) return false;
	song.waveCount[slot] = count;
	for (uint32_t i = 0; i < count; i++) {
		const uint32_t offset = rd32(data + 0x3C + i * 4);
		if (offset > size || size - offset < 12) return false;
		const uint8_t *w = data + offset;
		const int type = w[0];
		uint32_t loopStart = rd16(w + 6), length = rd32(w + 8);
		const uint32_t bytes = (loopStart + length) * 4;
		if (length > 0x40000 || bytes > size - offset - 12 || bytes < 4) return false;
		const uint8_t *src = w + 12;
		Wave &wave = song.waves[slot][i];
		wave.loop = w[1];
		wave.timer = rd16(w + 4);
		uint32_t samples;
		if (type == 0) samples = bytes, loopStart *= 4;
		else if (type == 1) samples = bytes / 2, loopStart *= 2;
		else if (type == 2) samples = (bytes - 4) * 2, loopStart = loopStart ? (loopStart - 1) * 8 : 0;
		else return false;
		// Positions are 16.16 fixed point
		if (!samples || samples > 0xF000 || loopStart >= samples) return false;
		wave.pcm = (int16_t *)malloc(samples * sizeof(int16_t));
		if (!wave.pcm) return false;
		if (type == 0) for (uint32_t s = 0; s < samples; s++) wave.pcm[s] = (int16_t)(src[s] << 8);
		else if (type == 1) for (uint32_t s = 0; s < samples; s++) wave.pcm[s] = (int16_t)rd16(src + s * 2);
		else decodeAdpcm(wave.pcm, src, bytes - 4);
		wave.loopStart = loopStart;
		wave.startDelay = type == 2 ? 3 + 8 : 3; // ADPCM also has to go through its header
		wave.total = samples;
	}
	return true;
}

static uint8_t *copyOf(const uint8_t *data, uint32_t size) {
	// Zero padding, so that reading slightly past the end stays harmless
	uint8_t *copy = (uint8_t *)malloc(size + 16);
	if (!copy) return NULL;
	memcpy(copy, data, size);
	memset(copy + size, 0, 16);
	return copy;
}

static bool parseArchive(const uint8_t *d, uint32_t size) {
	if (size < 0x40 || memcmp(d, "SDAT", 4)) return false;
	const uint32_t info = rd32(d + 0x18), fat = rd32(d + 0x20);
	if (info > size - 0x40 || fat > size - 12) return false;
	const uint32_t fileCount = rd32(d + fat + 8);
	if (fileCount > (size - fat - 12) / 16) return false;

	// Finds an entry of one of the record tables in the info block
	auto entry = [&](int record, uint32_t index) -> const uint8_t * {
		const uint32_t table = rd32(d + info + 8 + record * 4);
		if (!table || table > size - info - 4) return NULL;
		const uint8_t *t = d + info + table;
		if (index >= rd32(t) || table + 8 + index * 4 > size - info) return NULL;
		const uint32_t offset = rd32(t + 4 + index * 4);
		if (!offset || offset > size - info - 12) return NULL;
		return d + info + offset;
	};
	auto file = [&](uint32_t id, uint32_t &fileSize) -> const uint8_t * {
		if (id >= fileCount) return NULL;
		const uint32_t offset = rd32(d + fat + 12 + id * 16);
		fileSize = rd32(d + fat + 16 + id * 16);
		if (offset > size || fileSize > size - offset) return NULL;
		return d + offset;
	};

	uint32_t n;
	const uint8_t *seqInfo = entry(0, 0);
	if (!seqInfo) return false;
	const uint8_t *f = file(rd16(seqInfo), n);
	if (!f || n < 0x1D || memcmp(f, "SSEQ", 4)) return false;
	const uint32_t dataOffset = rd32(f + 0x18);
	if (dataOffset >= n) return false;
	song.seqSize = n - dataOffset;
	song.seq = copyOf(f + dataOffset, song.seqSize);
	song.seqVol = kScaleTable[seqInfo[6] & 0x7F];

	const uint8_t *bankInfo = entry(2, rd16(seqInfo + 4));
	if (!song.seq || !bankInfo) return false;
	f = file(rd16(bankInfo), n);
	if (!f || n < 0x3C || memcmp(f, "SBNK", 4)) return false;
	song.bankSize = n;
	song.bank = copyOf(f, n);
	if (!song.bank) return false;

	for (int i = 0; i < 4; i++) {
		const uint32_t archive = rd16(bankInfo + 4 + i * 2);
		if (archive == 0xFFFF) continue;
		const uint8_t *waveInfo = entry(3, archive);
		if (!waveInfo) return false;
		f = file(rd16(waveInfo), n);
		if (!f || !loadWaves(i, f, n)) return false;
	}
	return true;
}

void nitroMusicFree(void) {
	song.loaded = false;
	for (int i = 0; i < 4; i++) {
		if (song.waves[i]) {
			for (uint32_t w = 0; w < song.waveCount[i]; w++) free(song.waves[i][w].pcm);
			free(song.waves[i]);
		}
	}
	free(song.seq);
	free(song.bank);
	memset(&song, 0, sizeof(song));
}

bool nitroMusicLoaded(void) { return song.loaded; }

bool nitroMusicLoad(const char *path) {
	nitroMusicFree();
	FILE *file = fopen(path, "rb");
	if (!file) return false;
	fseek(file, 0, SEEK_END);
	const long size = ftell(file);
	fseek(file, 0, SEEK_SET);
	bool ok = false;
	if (size > 0 && size <= 0x100000) {
		uint8_t *data = (uint8_t *)malloc(size);
		if (data) {
			ok = fread(data, 1, size, file) == (size_t)size && parseArchive(data, size);
			free(data);
		}
	}
	fclose(file);
	if (!ok) {
		nitroMusicFree();
		return false;
	}
	song.loaded = true;
	nitroMusicRestart(0x12345678);
	return true;
}

//---------------------------------------------------------------------------
// Channels
//---------------------------------------------------------------------------

static inline int sustainLevel(int v) { return kSustainTable[v & 0x80 ? 0x7F : v]; }

static inline int attackRate(int v) {
	if (v & 0x80) v = 0;
	return v >= 0x6D ? kAttackTable[0x7F - v] : 0xFF - v;
}

static inline int fallRate(int v) {
	if (v & 0x80) v = 0;
	if (v == 0x7F) return 0xFFFF;
	if (v == 0x7E) return 0x3C00;
	if (v < 0x32) return (v << 1) + 1;
	return 0x1E00 / (0x7E - v);
}

static inline int sine(int v) {
	if (v < 32) return kSineTable[v];
	if (v < 64) return kSineTable[64 - v];
	if (v < 96) return -kSineTable[v - 64];
	return -kSineTable[128 - v];
}

static uint16_t adjustTimer(uint16_t base, int pitch) {
	int shift = 0;
	pitch = -pitch;
	while (pitch < 0) shift--, pitch += 0x300;
	while (pitch >= 0x300) shift++, pitch -= 0x300;
	uint64_t timer = (uint64_t)base * ((uint32_t)kPitchTable[pitch] + 0x10000);
	shift -= 16;
	if (shift <= 0) timer = shift > -64 ? timer >> -shift : 0;
	else if (shift >= 32 || (timer & (~0ULL << (32 - shift)))) return 0xFFFF;
	else timer <<= shift;
	if (timer < 0x10) return 0x10;
	return timer > 0xFFFF ? 0xFFFF : timer;
}

static void killChannel(Channel &c) {
	c.state = CH_NONE;
	c.track = -1;
	c.prio = 0;
	c.vol = 0;
	c.noteLength = -1;
	c.playing = false;
}

static void releaseChannel(Channel &c) {
	c.noteLength = -1;
	c.prio = 1;
	c.state = CH_RELEASE;
}

static void copyVolume(Channel &c, const Track &t) {
	const int v = masterVol + song.seqVol + sustainLevel(t.vol) + sustainLevel(t.expr);
	c.extAmpl = v < -AMPL_K ? -AMPL_K : v;
}

static void copyTune(Channel &c, const Track &t) {
	c.extTune = (c.key - c.baseKey) * 64 + ((t.bend * t.bendRange) >> 1);
}

static void copyModulation(Channel &c, const Track &t) {
	c.modType = t.modType;
	c.modSpeed = t.modSpeed;
	c.modDepth = t.modDepth;
	c.modRange = t.modRange;
	c.modDelay = t.modDelay;
}

static void copyPortamento(Channel &c, const Track &t) {
	c.manualSweep = false;
	c.sweepPitch = t.sweepPitch;
	c.sweepCnt = 0;
	if (!t.porta) {
		c.sweepLen = 0;
		return;
	}
	c.sweepPitch += (t.portaKey - c.key) * 64;
	if (!t.portaTime) {
		c.sweepLen = c.noteLength;
		c.manualSweep = true;
	} else {
		c.sweepLen = (uint32_t)(abs(c.sweepPitch) * t.portaTime * t.portaTime) >> 11;
	}
}

static Channel *allocChannel(ChannelKind kind, int prio) {
	static const uint8_t order[] = { 4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13 };
	static const uint8_t psg[] = { 8, 9, 10, 11, 12, 13 };
	static const uint8_t noise[] = { 14, 15 };
	const uint8_t *list = kind == KIND_PCM ? order : kind == KIND_PSG ? psg : noise;
	const int count = kind == KIND_PCM ? 16 : kind == KIND_PSG ? 6 : 2;
	Channel *best = NULL;
	for (int i = 0; i < count; i++) {
		Channel &c = channels[list[i]];
		if (best && (c.prio > best->prio || (c.prio == best->prio && best->vol <= c.vol))) continue;
		best = &c;
	}
	if (!best || prio < best->prio) return NULL;
	best->noteLength = -1;
	best->vol = 0x7FF;
	return best;
}

static int findNote(int patch, int key, NoteDef &def) {
	if (patch >= (int)rd32(song.bank + 0x38) || 0x3Cu + patch * 4 + 4 > song.bankSize) return 0;
	const uint8_t *p = song.bank + 0x3C + patch * 4;
	int type = p[0];
	const uint32_t offset = rd16(p + 1);
	if (!type || offset + 10 > song.bankSize) return 0;
	p = song.bank + offset;
	if (type == 16) {			// One definition per key
		if (key < p[0] || key > p[1]) return 0;
		p += 2 + (key - p[0]) * 12;
	} else if (type == 17) {	// Up to 8 key ranges
		int region = 0;
		while (region < 8 && p[region] && key > p[region]) region++;
		if (region == 8 || !p[region]) return 0;
		p += 8 + region * 12;
	}
	if (type >= 16) {
		if (p + 12 > song.bank + song.bankSize) return 0;
		type = rd16(p);
		p += 2;
	}
	def.wave = rd16(p);
	def.archive = rd16(p + 2);
	def.baseKey = p[4];
	def.attack = p[5];
	def.decay = p[6];
	def.sustain = p[7];
	def.release = p[8];
	def.pan = p[9];
	return type;
}

static void noteOn(int trackId, int key, int velocity, int length) {
	Track &t = tracks[trackId];
	NoteDef def;
	const int type = findNote(t.patch, key, def);
	if (type < 1 || type > 3) return;

	const ChannelKind kind = type == 1 ? KIND_PCM : type == 2 ? KIND_PSG : KIND_NOISE;
	const Wave *wave = NULL;
	if (kind == KIND_PCM) {
		if (def.archive >= 4 || def.wave >= song.waveCount[def.archive]) return;
		wave = &song.waves[def.archive][def.wave];
	}
	Channel *found = allocChannel(kind, t.prio);
	if (!found) return;
	Channel &c = *found;
	c.kind = kind;
	c.wave = wave;
	c.duty = def.wave & 7;
	c.baseTimer = kind == KIND_PCM ? wave->timer : 0x1000000 / (440 * 8);
	c.posn = 0;
	c.step = 0;
	c.noise = 0x7FFF;
	c.noiseOut = 0;
	// Like on the hardware, the first sample is not heard right away
	c.startDelay = (kind == KIND_PCM ? wave->startDelay : 1) << 16;
	c.playing = false;

	c.state = CH_START;
	c.track = trackId;
	c.updates = 0;
	c.prio = t.prio;
	c.key = key;
	c.baseKey = kind == KIND_PCM ? def.baseKey : 69;
	c.velocity = sustainLevel(velocity);
	c.pan = def.pan - 64;
	c.modDelayCnt = 0;
	c.modCounter = 0;
	c.noteLength = length;
	c.attack = attackRate(t.a == 0xFF ? def.attack : t.a);
	c.decay = fallRate(t.d == 0xFF ? def.decay : t.d);
	c.sustain = t.s == 0xFF ? def.sustain : t.s;
	c.release = fallRate(t.r == 0xFF ? def.release : t.r);
	copyVolume(c, t);
	c.extPan = t.pan;
	copyTune(c, t);
	copyModulation(c, t);
	copyPortamento(c, t);
	t.portaKey = key;
}

static void noteOnTie(int trackId, int key, int velocity) {
	Track &t = tracks[trackId];
	for (int i = 0; i < MAX_CHANNELS; i++) {
		Channel &c = channels[i];
		if (c.state == CH_NONE || c.state == CH_RELEASE || c.track != trackId) continue;
		c.updates = UPD_TIMER;
		c.prio = t.prio;
		c.key = key;
		c.velocity = sustainLevel(velocity);
		c.modDelayCnt = 0;
		c.modCounter = 0;
		copyVolume(c, t);
		copyTune(c, t);
		copyModulation(c, t);
		copyPortamento(c, t);
		t.portaKey = key;
		return;
	}
	noteOn(trackId, key, velocity, -1);
}

static void applyTrackUpdates(Channel &c) {
	if (c.track < 0) return;
	const Track &t = tracks[c.track];
	if (!t.updates) return;
	if ((t.updates & UPD_LEN) && c.state > CH_START) {
		if (c.state < CH_RELEASE && !--c.noteLength) releaseChannel(c);
		if (c.manualSweep && c.sweepCnt < c.sweepLen) c.sweepCnt++;
	}
	if (t.updates & UPD_VOL) copyVolume(c, t), c.updates |= UPD_VOL;
	if (t.updates & UPD_PAN) c.extPan = t.pan, c.updates |= UPD_PAN;
	if (t.updates & UPD_TIMER) copyTune(c, t), c.updates |= UPD_TIMER;
	if (t.updates & UPD_MOD) {
		const int old = c.modType;
		copyModulation(c, t);
		if (old != c.modType) c.updates |= UPD_VOL | UPD_PAN | UPD_TIMER;
	}
}

static void updateChannel(Channel &c) {
	if (c.state == CH_NONE) return;
	if (c.state > CH_START && !c.playing) {
		killChannel(c);
		return;
	}
	const bool starting = c.state == CH_START;
	const bool sweeping = c.sweepPitch && c.sweepLen && c.sweepCnt <= c.sweepLen;
	bool volume = (c.updates & UPD_VOL) || c.state != CH_SUSTAIN;
	bool pan = (c.updates & UPD_PAN) || starting;
	bool timer = (c.updates & UPD_TIMER) || starting || sweeping;

	switch (c.state) {
		case CH_START:
			c.playing = true;
			c.ampl = AMPL_THRESHOLD;
			c.state = CH_ATTACK;
			// Fall through
		case CH_ATTACK: {
			const int old = c.ampl >> 7;
			int ampl = c.ampl;
			do ampl = ampl * c.attack / 256;
			while ((ampl >> 7) == old && ampl);
			c.ampl = ampl;
			if (!ampl) c.state = CH_DECAY;
			break;
		}
		case CH_DECAY: {
			const int level = sustainLevel(c.sustain) * 128;
			c.ampl -= c.decay;
			if (c.ampl <= level) {
				c.ampl = level;
				c.state = CH_SUSTAIN;
			}
			break;
		}
		case CH_RELEASE:
			c.ampl -= c.release;
			if (c.ampl <= AMPL_THRESHOLD) {
				killChannel(c);
				return;
			}
			break;
		default:
			break;
	}

	int mod = 0;
	bool modulating = c.modDepth;
	if (modulating && c.modDelayCnt < c.modDelay) {
		c.modDelayCnt++;
		modulating = false;
	}
	if (modulating) {
		if (c.modType == 0) timer = true;
		else if (c.modType == 1) volume = true;
		else if (c.modType == 2) pan = true;
		mod = sine(c.modCounter >> 8) * c.modRange * c.modDepth;
		mod = c.modType ? mod >> 8 : (mod * 60) >> 14;
		c.modCounter = (c.modCounter + (c.modSpeed << 6)) & 0x7FFF;
	}

	if (timer) {
		int pitch = c.extTune;
		if (modulating && !c.modType) pitch += mod;
		if (sweeping) {
			pitch += (int64_t)c.sweepPitch * (int)(c.sweepLen - c.sweepCnt) / (int)c.sweepLen;
			if (!c.manualSweep) c.sweepCnt++;
		}
		const uint32_t t = pitch ? adjustTimer(c.baseTimer, pitch) : c.baseTimer;
		// Channels run at (ARM7 clock / 2) / timer, the mixer at ARM7 clock / 1024
		c.step = ((512u << 16) + (t >> 1)) / (t ? t : 1);
	}

	if (volume) {
		int v = (c.ampl >> 7) + c.extAmpl + c.velocity;
		if (modulating && c.modType == 1) v += mod;
		v += AMPL_K;
		if (v < 0) v = 0;
		if (v > AMPL_K) v = AMPL_K;
		const int shift = v < AMPL_K - 240 ? 4 : v < AMPL_K - 120 ? 2 : v < AMPL_K - 60 ? 1 : 0;
		c.vol = (kVolumeTable[v] << 4) >> shift;
	}
	if (volume || pan) {
		int p = c.pan + c.extPan + 64;
		if (modulating && c.modType == 2) p += mod;
		if (p < 0) p = 0;
		if (p >= 127) p = 128;
		// vol is 0-127 << 4 and the pan 0-128, so both gains fit in 15 bits
		c.gainL = (c.vol * (128 - p)) >> 3;
		c.gainR = (c.vol * p) >> 3;
	}
	c.updates = 0;
}

//---------------------------------------------------------------------------
// Sequencer
//---------------------------------------------------------------------------

// Same generator as Nintendo's sound driver
static int randomValue(int range) {
	randomState = randomState * 1664525u + 1013904223u;
	return (int)(((randomState >> 16) * (uint32_t)range) >> 16);
}

static void openTrack(int id, uint32_t offset) {
	if (id >= MAX_TRACKS) return;
	Track &t = tracks[id];
	memset(&t, 0, sizeof(t));
	t.used = true;
	t.noteWait = true;
	t.pos = song.seq + (offset < song.seqSize ? offset : song.seqSize);
	t.prio = 64;
	t.portaKey = 60;
	t.vol = t.expr = 127;
	t.bendRange = 2;
	t.a = t.d = t.s = t.r = 0xFF;
	t.modRange = 1;
	t.modSpeed = 16;
}

static int readVar(const uint8_t *&p) {
	int value = 0, b, n = 0;
	do {
		b = *p++;
		value = (value << 7) | (b & 0x7F);
	} while ((b & 0x80) && ++n < 4);
	return value;
}

static inline uint32_t read24(const uint8_t *&p) {
	p += 3;
	return p[-3] | p[-2] << 8 | p[-1] << 16;
}

static inline int read16(const uint8_t *&p) {
	p += 2;
	return (int16_t)(p[-2] | p[-1] << 8);
}

static void jump(Track &t, uint32_t offset) {
	t.pos = song.seq + (offset < song.seqSize ? offset : song.seqSize);
}

static inline bool usesVariable(int cmd) { return cmd >= 0xB0 && cmd <= 0xBD; }

// Steps over one command, for a condition that was not met
static void skipCommand(Track &t) {
	const uint8_t *&p = t.pos;
	const int cmd = *p++;
	int bytes = 0;
	bool var = false;
	if (cmd < 0x80) bytes = 1, var = true;
	else if (cmd == 0x80 || cmd == 0x81) var = true;
	else if (cmd == 0xA0 || cmd == 0xA1) {
		const int sub = *p++;
		bytes = (cmd == 0xA0 ? 4 : 1) + ((usesVariable(sub) || sub < 0x80) ? 1 : 0);
	} else if (cmd == 0x93) bytes = 4;
	else if (cmd == 0x94 || cmd == 0x95 || usesVariable(cmd)) bytes = 3;
	else if (cmd >= 0xC0 && cmd <= 0xD7) bytes = 1;
	else if (cmd == 0xE0 || cmd == 0xE1 || cmd == 0xE3 || cmd == 0xFE) bytes = 2;
	p += bytes;
	if (var) readVar(p);
}

static void setVariable(int cmd, int index, int value) {
	int16_t &v = variables[index & 31];
	switch (cmd) {
		case 0xB0: v = value; break;
		case 0xB1: v += value; break;
		case 0xB2: v -= value; break;
		case 0xB3: v *= value; break;
		case 0xB4: if (value) v /= value; break;
		case 0xB5: v = value < 0 ? v >> (-value & 31) : v << (value & 31); break;
		case 0xB6: v = value < 0 ? -randomValue(1 - value) : randomValue(value + 1); break;
	}
}

static void runTrack(int id) {
	Track &t = tracks[id];
	t.updates |= UPD_LEN;
	if (t.ended) return;
	if (t.wait && --t.wait) return;

	const uint8_t *&p = t.pos;
	const uint8_t *end = song.seq + song.seqSize;
	for (int n = 0; !t.wait; n++) {
		if (p >= end || n >= MAX_COMMANDS) {
			t.ended = p >= end;
			t.wait = 1;
			return;
		}
		int cmd = *p++;

		// The last argument of a command can be replaced by a random value or a variable
		bool replaced = false;
		int extra = 0, value = 0;
		if (cmd == 0xA0 || cmd == 0xA1) {
			const bool random = cmd == 0xA0;
			cmd = *p++;
			if (usesVariable(cmd) || cmd < 0x80) extra = *p++;
			if (random) {
				const int low = read16(p), high = read16(p);
				value = low + randomValue(high - low + 1);
			} else {
				value = variables[*p++ & 31];
			}
			replaced = true;
		}
		auto arg8 = [&]() -> int { return replaced ? value : *p++; };
		auto arg16 = [&]() -> int { return replaced ? value : read16(p); };
		auto argVar = [&]() -> int { return replaced ? value : readVar(p); };

		if (cmd < 0x80) {
			const int velocity = replaced ? extra : *p++;
			const int length = argVar();
			int key = cmd + t.transpose;
			if (key < 0) key = 0;
			if (key > 127) key = 127;
			if (t.noteWait) t.wait = length;
			if (t.tie) noteOnTie(id, key, velocity);
			else noteOn(id, key, velocity, length);
			continue;
		}
		if (usesVariable(cmd)) {
			const int index = replaced ? extra : *p++;
			const int operand = arg16();
			const int v = variables[index & 31];
			switch (cmd) {
				case 0xB8: t.compare = v == operand; break;
				case 0xB9: t.compare = v >= operand; break;
				case 0xBA: t.compare = v > operand; break;
				case 0xBB: t.compare = v <= operand; break;
				case 0xBC: t.compare = v < operand; break;
				case 0xBD: t.compare = v != operand; break;
				default: setVariable(cmd, index, operand); break;
			}
			continue;
		}
		switch (cmd) {
			case 0x80: t.wait = argVar(); break;
			case 0x81: t.patch = argVar(); break;
			case 0x93: { const int track = *p++; const uint32_t offset = read24(p); if (track != id) openTrack(track, offset); break; }
			case 0x94: jump(t, read24(p)); break;
			case 0x95: {
				const uint32_t offset = read24(p);
				if (t.stackPos < STACK_SIZE) {
					t.stackIsLoop[t.stackPos] = false;
					t.stack[t.stackPos++] = p;
					jump(t, offset);
				}
				break;
			}
			case 0xFD:
				if (t.stackPos && !t.stackIsLoop[t.stackPos - 1]) p = t.stack[--t.stackPos];
				break;
			case 0xD4: {
				const int count = arg8();
				if (t.stackPos < STACK_SIZE) {
					t.loopCount[t.stackPos] = count;
					t.stackIsLoop[t.stackPos] = true;
					t.stack[t.stackPos++] = p;
				}
				break;
			}
			case 0xFC:
				if (t.stackPos && t.stackIsLoop[t.stackPos - 1]) {
					uint8_t &count = t.loopCount[t.stackPos - 1];
					if (!count || --count) p = t.stack[t.stackPos - 1];
					else t.stackPos--;
				}
				break;
			case 0xA2: if (!t.compare) skipCommand(t); break;
			case 0xC0: t.pan = arg8() - 64; t.updates |= UPD_PAN; break;
			case 0xC1: t.vol = arg8(); t.updates |= UPD_VOL; break;
			case 0xC2:
				masterVol = sustainLevel(arg8() & 0x7F);
				for (int i = 0; i < MAX_TRACKS; i++) tracks[i].updates |= UPD_VOL;
				break;
			case 0xC3: t.transpose = arg8(); break;
			case 0xC4: t.bend = arg8(); t.updates |= UPD_TIMER; break;
			case 0xC5: t.bendRange = arg8(); t.updates |= UPD_TIMER; break;
			case 0xC6: t.prio = arg8(); break;
			case 0xC7: t.noteWait = arg8(); break;
			case 0xC8:
				t.tie = arg8();
				for (int i = 0; i < MAX_CHANNELS; i++)
					if (channels[i].state != CH_NONE && channels[i].state != CH_RELEASE && channels[i].track == id) releaseChannel(channels[i]);
				break;
			case 0xC9: t.portaKey = arg8() + t.transpose; t.porta = true; break;
			case 0xCA: t.modDepth = arg8(); t.updates |= UPD_MOD; break;
			case 0xCB: t.modSpeed = arg8(); t.updates |= UPD_MOD; break;
			case 0xCC: t.modType = arg8(); t.updates |= UPD_MOD; break;
			case 0xCD: t.modRange = arg8(); t.updates |= UPD_MOD; break;
			case 0xCE: t.porta = arg8(); break;
			case 0xCF: t.portaTime = arg8(); break;
			case 0xD0: t.a = arg8(); break;
			case 0xD1: t.d = arg8(); break;
			case 0xD2: t.s = arg8(); break;
			case 0xD3: t.r = arg8(); break;
			case 0xD5: t.expr = arg8(); t.updates |= UPD_VOL; break;
			case 0xD6: case 0xD7: arg8(); break;
			case 0xE0: t.modDelay = arg16(); t.updates |= UPD_MOD; break;
			case 0xE1: tempo = arg16(); break;
			case 0xE3: t.sweepPitch = arg16(); break;
			case 0xFE: p += 2; break;
			case 0xFF: t.ended = true; return;
			default: break;
		}
	}
}

static void update(void) {
	for (int i = 0; i < MAX_CHANNELS; i++) applyTrackUpdates(channels[i]);
	for (int i = 0; i < MAX_TRACKS; i++) tracks[i].updates = 0;
	for (int i = 0; i < MAX_CHANNELS; i++) updateChannel(channels[i]);
	while (tempoCount >= 240) {
		tempoCount -= 240;
		for (int i = 0; i < MAX_TRACKS; i++)
			if (tracks[i].used) runTrack(i);
	}
	tempoCount += tempo;
}

void nitroMusicRestart(uint32_t seed) {
	memset(tracks, 0, sizeof(tracks));
	memset(channels, 0, sizeof(channels));
	for (int i = 0; i < MAX_CHANNELS; i++) killChannel(channels[i]);
	memset(variables, 0xFF, sizeof(variables));
	tempo = 120;
	tempoCount = 240;
	masterVol = 0;
	randomState = seed;
	samplesToUpdate = 0;
	oddUpdate = false;
	if (song.loaded || song.seq) openTrack(0, 0);
}

//---------------------------------------------------------------------------
// Mixer
//---------------------------------------------------------------------------

MIX_CODE static void mixPcm(Channel &c, int32_t *out, int frames) {
	const int16_t *pcm = c.wave->pcm;
	const uint32_t end = c.wave->total << 16, loopLength = (c.wave->total - c.wave->loopStart) << 16;
	uint32_t pos = c.posn;
	const uint32_t step = c.step;
	const int32_t left = c.gainL, right = c.gainR;
	while (frames > 0) {
		// How far until the end of the wave?
		int run = frames;
		if (step && (end - pos - 1) / step < (uint32_t)run) run = (end - pos - 1) / step + 1;
		frames -= run;
		if (left | right) {
			do {
				const int32_t s = pcm[pos >> 16];
				pos += step;
				*out++ += (s * left) >> 8;
				*out++ += (s * right) >> 8;
			} while (--run);
		} else {
			pos += step * run;
			out += run * 2;
		}
		if (pos >= end) {
			if (!c.wave->loop) {
				c.playing = false;
				return;
			}
			do pos -= loopLength; while (pos >= end);
		}
	}
	c.posn = pos;
}

MIX_CODE static void mixPsg(Channel &c, int32_t *out, int frames) {
	uint32_t pos = c.posn;
	if (c.kind == KIND_PSG) {
		// Low for 7 - duty steps, then high
		const uint32_t low = c.duty == 7 ? 8 : 7 - c.duty;
		do {
			const int32_t s = ((pos >> 16) & 7) < low ? -0x7FFF : 0x7FFF;
			pos += c.step;
			*out++ += (s * c.gainL) >> 8;
			*out++ += (s * c.gainR) >> 8;
		} while (--frames);
	} else {
		do {
			for (uint32_t steps = pos >> 16; steps; steps--) {
				if (c.noise & 1) c.noise = (c.noise >> 1) ^ 0x6000, c.noiseOut = -0x7FFF;
				else c.noise >>= 1, c.noiseOut = 0x7FFF;
			}
			pos = (pos & 0xFFFF) + c.step;
			*out++ += (c.noiseOut * c.gainL) >> 8;
			*out++ += (c.noiseOut * c.gainR) >> 8;
		} while (--frames);
	}
	c.posn = pos;
}

MIX_CODE static void writeOutput(int16_t *out, const int32_t *in, int samples) {
	do {
		int32_t s = ((*in++ >> 7) * OUTPUT_GAIN) >> 8;
		if (s > 0x7FFF) s = 0x7FFF;
		if (s < -0x8000) s = -0x8000;
		*out++ = s;
	} while (--samples);
}

void nitroMusicRender(int16_t *out, int frames) {
	if (!song.loaded) {
		memset(out, 0, frames * 2 * sizeof(int16_t));
		return;
	}
	while (frames > 0) {
		if (!samplesToUpdate) {
			update();
			// The driver updates every 64 * 2728 cycles, or 170.5 samples
			samplesToUpdate = oddUpdate ? 171 : 170;
			oddUpdate = !oddUpdate;
		}
		const int run = frames < samplesToUpdate ? frames : samplesToUpdate;
		memset(mixBuffer, 0, run * 2 * sizeof(int32_t));
		for (int i = 0; i < MAX_CHANNELS; i++) {
			Channel &c = channels[i];
			if (c.state <= CH_START || !c.playing) continue;
			int skip = 0;
			if (c.startDelay) {
				while (skip < run && c.startDelay > c.step) c.startDelay -= c.step, skip++;
				if (skip == run) continue;
				c.posn = c.step - c.startDelay;
				c.startDelay = 0;
				if (++skip == run) continue;
			}
			if (c.kind == KIND_PCM) mixPcm(c, mixBuffer + skip * 2, run - skip);
			else mixPsg(c, mixBuffer + skip * 2, run - skip);
		}
		writeOutput(out, mixBuffer, run * 2);
		out += run * 2;
		frames -= run;
		samplesToUpdate -= run;
	}
}
