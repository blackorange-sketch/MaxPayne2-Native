// binkw32.dll (RAD Bink video, used by the render driver for the intro and cut-scene movies). Video playback
// comes later (decoding Bink 1 in software); for now BinkOpen fails, which the driver treats as "no movie":
// it returns false and the game goes on (menu attract movie, intros and cut-scenes are skipped).
#include "rt.h"

#define BK "binkw32.dll"
using namespace rt;

IMP_ID(BK, "_BinkOpen@8", BinkOpen, 8)
{
	static int n = 0;
	if (n++ < 20) log("bink: BinkOpen('%s', %x): movies are not supported yet, skipped", ansiToUtf8(gstr(ARG(0))).c_str(), ARG(1));
	SET(0);
}
IMP_ID(BK, "_BinkOpenDirectSound@4", BinkOpenDirectSound, 4) { SET(0); }
IMP_ID(BK, "_BinkSetSoundSystem@8", BinkSetSoundSystem, 8) { SET(1); }
IMP_ID(BK, "_BinkSetSoundTrack@8", BinkSetSoundTrack, 8) { SET(0); }
IMP_ID(BK, "_BinkClose@4", BinkClose, 4) { SET(0); }
IMP_ID(BK, "_BinkNextFrame@4", BinkNextFrame, 4) { SET(0); }
IMP_ID(BK, "_BinkWait@4", BinkWait, 4) { SET(0); }
IMP_ID(BK, "_BinkDoFrame@4", BinkDoFrame, 4) { SET(0); }
IMP_ID(BK, "_BinkCopyToBufferRect@44", BinkCopyToBufferRect, 44) { SET(0); }
