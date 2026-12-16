// The emulated window system (user32.cpp), for the platform layer: screen size, input events, the game's window.
#pragma once
#include <cstdint>

namespace user32
{
extern int screenW, screenH;   // what GetSystemMetrics reports (the phone's screen)
uint32_t send(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l);    // SendMessage, on the calling guest thread
void post(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l);        // PostMessage (any host thread)
uint32_t callProc(uint32_t proc, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l);
uint32_t mainWindow();                                                 // first visible top-level window
void activate(uint32_t hwnd);   // makes a top-level window active (WM_ACTIVATEAPP, WM_ACTIVATE, focus)
void setKey(int vk, bool down);
void setCursorPos(int x, int y);
}
