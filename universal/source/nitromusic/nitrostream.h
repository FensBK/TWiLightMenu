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
// Call this from the VBlank handler: the main loop can be busy for many frames.
void nitroStreamUpdate(void);

// Silence before the music, in stereo samples at NITROMUSIC_RATE
void nitroStreamSetDelay(u32 frames);
