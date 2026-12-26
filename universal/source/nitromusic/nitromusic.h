/*
 * nitromusic: plays the first sequence of a Nintendo DS sound archive (SDAT)
 * by synthesizing it in software, so sequences that randomize themselves
 * (like the DSi Menu's) sound different on every playthrough.
 *
 * The sequencer is based on FeOS Sound System by fincs (WTFPL).
 * No sound data is included: the archive is read from the SD card.
 *
 * After nitroMusicLoad() succeeds, nitroMusicRender() does no file access and
 * no memory allocation, so it can also be called from an interrupt handler.
 */
#pragma once
#include <stdint.h>

// Rate of the DS sound mixer (33513982 / 1024)
#define NITROMUSIC_RATE 32728

bool nitroMusicLoad(const char *path);
void nitroMusicFree(void);
bool nitroMusicLoaded(void);

// Starts over from the beginning of the sequence
void nitroMusicRestart(uint32_t seed);

// Writes interleaved 16-bit stereo. `frames` is the number of left/right pairs.
void nitroMusicRender(int16_t *out, int frames);
