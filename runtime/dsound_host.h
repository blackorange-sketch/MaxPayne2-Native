// Sound the runtime plays itself (movie soundtracks), mixed with the game's DirectSound buffers (dsound.cpp).
#pragma once
#include <cstdint>

namespace dsound
{
void* streamOpen(int rate, int channels);                 // interleaved 16-bit PCM, 1 or 2 channels
void streamWrite(void* s, const int16_t* pcm, int frames);
int streamQueued(void* s);                                // frames not yet played
void streamClose(void* s);
}
