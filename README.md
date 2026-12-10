# Max Payne 2 Native

Max Payne 2: The Fall of Max Payne (PC, 2003) running natively on Android (arm64) — static recompilation of the
game's x86 code, no Winlator, no Box64 — with touch controls and gamepad support.

**Status: early work.** The lifter covers the whole game; the runtime that starts it on Android is being written.
There is no APK yet.

You need your own copy of the game. This repository contains no game files and no code generated from them.

## How it works

1. **prelink** (`tools/prelink.py`) lays MaxPayne2.exe and the DLLs it loads out in one 32-bit address space: all game
   DLLs ask for the same base address, so each one gets its own and is rebased offline.
2. **analyze** (`tools/analyze.cpp`) finds the functions of each module (exports, pointers, recursive descent).
3. **lift** (`tools/lift.cpp`, `tools/lift_pe.cpp`) turns every x86 function into C, compiled for arm64 by the NDK.
4. **runtime** (`runtime/`): guest memory, the Win32 functions the game calls, and a native render driver: the engine
   loads its renderer as a plug-in (`e2_d3d8_driver_mfc.dll`), which is replaced by an OpenGL ES 3 driver
   (Vulkan later) instead of translating Direct3D 8 call by call.

The lifter and CPU core come from [RA3 Native](https://github.com/blackorange-sketch/RA3-Native).

## Supported game version

| Release | Executable | Status |
|---|---|---|
| Russian (1C), patch 1.01 | MaxPayne2.exe 1.1.102.0 | in progress |

Other releases (retail 1.01, Steam, GOG) will be checked later.

## Lifter coverage (1.01)

67 284 functions in 23 modules, 97.1 % lifted completely; in the game's own modules 97–100 %. Most of the rest is data
decoded as code; the CRT and render driver also hold SSE2 / 3DNow! paths that the CPU detection will steer around.
The CI's *Lift* workflow publishes the full report.

## Building

GitHub Actions only (see `.github/workflows/`). The game files are read from a private repository with the
`GAME_REPO_TOKEN` secret and never leave the job.

## License

GPL-3.0. Max Payne 2 is © Remedy Entertainment / Rockstar Games; this project is not affiliated with them.
