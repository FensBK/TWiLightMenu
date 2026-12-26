/*
 * nitrostream: plays nitromusic through a maxmod stream, in 16-bit stereo.
 */
#pragma once
#include <nds.h>
#include <maxmod9.h>

// Loads a sound archive and gets the stream ready. Returns false if the file
// does not exist or can't be played.
bool nitroStreamLoad(const char *path);
bool nitroStreamLoaded(void);

void nitroStreamBegin(void);
void nitroStreamEnd(void);	// Can be started again with nitroStreamBegin()
void nitroStreamFree(void);

// Synthesizes the music that was played since the last call.
// Call this once per frame, either from the main loop or from the VBlank handler.
void nitroStreamUpdate(void);

// Silence before the music, in stereo samples at NITROMUSIC_RATE
void nitroStreamSetDelay(u32 frames);
