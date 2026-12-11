// Host input -> the game's DirectInput devices (keyboard and mouse). Touch controls and gamepads feed these:
// keys are DirectInput scan codes (DIK_*), mouse motion is relative (mickeys), buttons 0..7.
#pragma once
#include <cstdint>

namespace input
{
void key(int dik, bool down);
void mouseMove(int dx, int dy);
void mouseWheel(int dz);
void mouseButton(int b, bool down);
}
