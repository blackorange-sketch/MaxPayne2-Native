#!/usr/bin/env python3
"""prelink: lays Max Payne 2's modules out in one 32-bit guest address space, offline.

Every game DLL wants 0x10000000 (they all carry relocations), so the analysis, the lifter and the runtime need one
fixed layout decided before lifting: this tool rebases each module to its own address (relocations applied, the
header's ImageBase updated) and writes

  <out>/<module>             the rebased PE files (read by analyze, lift_pe and, on the phone, by the runtime loader)
  <out>/layout.txt           "<module> <base> <size> <entry>" per module, in load order (dependencies first)
  <out>/<module>.seeds.txt   exported code addresses (extra function starts for analyze: a DLL's code is mostly
                             reached from other modules, never from its own entry point)
  <out>/imports.txt          every IAT slot: "<slot> <module> <dll>!<name> <target>" with target = the export's
                             guest address when another module of the layout provides it, or "host" when the runtime
                             must implement it (KERNEL32, USER32, DSOUND, ...)

Reads the user's own files; the output stays inside the CI job like the generated code.

usage: prelink.py <game dir> <out dir>
"""
import os, sys
import pefile

# Modules that are lifted. Left out on purpose: binkw32 (replaced by an FFmpeg Bink decoder in the render driver),
# eax.dll (EAX goes to the runtime's DirectSound), and the tools the game never loads (BugReport, SysInfo, oleacc).
# The renderer e2_d3d8_driver_mfc.dll is lifted too: it is the reference for the native GLES driver and lets the
# first runs compare against the original path.
MODULES = [
    "MaxPayne2.exe",
    "msvcr71.dll", "msvcp71.dll", "mfc71.dll",
    "rlmfc.dll", "grphmfc.dll", "e2mfc.dll", "T_GraphMFC.dll", "PSysLibMFC.dll", "KF2MFC.dll",
    "sndmfc.dll", "X_HelpersMFC.dll", "X_MessageMFC.dll", "X_SharedDBMFC.dll", "X_Inputmfc.dll",
    "X_PhysicalSimulationMFC.dll", "X_LevelMFC.dll", "X_LevelRuntimeMFC.dll", "X_AudioMFC.dll",
    "X_ModesMFC.dll", "X_BasicModesMFC.dll", "X_GameObjectsMFC.dll",
    "e2_d3d8_driver_mfc.dll",
]
EXE_BASE = 0x00400000
DLL_START = 0x00600000      # right above MaxPayne2.exe (0x400000-0x56e000)
ALIGN = 0x10000
LIMIT = 0x02000000          # the runtime's heap starts here: the images must stay below


def find(gamedir, name):
    for f in os.listdir(gamedir):
        if f.lower() == name.lower():
            return os.path.join(gamedir, f)
    sys.exit(f"missing {name} in {gamedir}")


def rebase(pe, base):
    """Applies the base relocations to the file bytes and sets ImageBase; returns the reparsed PE.
    (pefile's relocate_image + write() writes its parsed header structures back over the patched bytes.)"""
    data = bytearray(pe.__data__)
    delta = (base - pe.OPTIONAL_HEADER.ImageBase) & 0xFFFFFFFF
    n = 0
    for blk in pe.DIRECTORY_ENTRY_BASERELOC:
        for e in blk.entries:
            if e.type == 0:          # IMAGE_REL_BASED_ABSOLUTE: padding
                continue
            if e.type != 3:          # only HIGHLOW is expected in a 32-bit image
                sys.exit(f"relocation type {e.type} at {e.rva:#x}")
            off = pe.get_offset_from_rva(e.rva)
            v = int.from_bytes(data[off:off + 4], "little")
            data[off:off + 4] = ((v + delta) & 0xFFFFFFFF).to_bytes(4, "little")
            n += 1
    off = pe.OPTIONAL_HEADER.get_file_offset() + 28   # ImageBase
    data[off:off + 4] = base.to_bytes(4, "little")
    return pefile.PE(data=bytes(data))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    gamedir, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    lower = {m.lower(): m for m in MODULES}

    pes, layout = {}, []
    nxt = DLL_START
    for m in MODULES:
        pe = pefile.PE(find(gamedir, m))
        if pe.FILE_HEADER.Machine != 0x14C:
            sys.exit(f"{m}: not x86-32")
        size = pe.OPTIONAL_HEADER.SizeOfImage
        if m.lower().endswith(".exe"):
            base = pe.OPTIONAL_HEADER.ImageBase
            if base != EXE_BASE:
                sys.exit(f"{m}: unexpected base {base:#x}")
        else:
            base = nxt
            nxt = (base + size + ALIGN - 1) & ~(ALIGN - 1)
            if pe.OPTIONAL_HEADER.ImageBase != base:
                if not hasattr(pe, "DIRECTORY_ENTRY_BASERELOC"):
                    sys.exit(f"{m}: no relocations, cannot move it to {base:#x}")
                pe = rebase(pe, base)
        pes[m] = pe
        layout.append((m, base, size, base + pe.OPTIONAL_HEADER.AddressOfEntryPoint))
    if nxt > LIMIT:
        sys.exit(f"images end at {nxt:#x}, above the heap start {LIMIT:#x}")

    # exports of every module: by name and by ordinal -> guest address (forwarders are not expected here)
    exports = {}
    for m, pe in pes.items():
        tab = {}
        base = pe.OPTIONAL_HEADER.ImageBase
        seeds = []
        if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
            for s in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                if s.forwarder:
                    sys.exit(f"{m}: forwarded export {s.name}")
                va = base + s.address
                tab["#%d" % s.ordinal] = va
                if s.name:
                    tab[s.name.decode()] = va
                sec = pe.get_section_by_rva(s.address)
                if sec is not None and sec.Characteristics & 0x20000000:
                    seeds.append(va)
        exports[m.lower()] = tab
        with open(os.path.join(out, m + ".seeds.txt"), "w") as f:
            for va in sorted(set(seeds)):
                f.write("%08x\n" % va)

    host = {}
    with open(os.path.join(out, "imports.txt"), "w") as f:
        for m, pe in pes.items():
            base = pe.OPTIONAL_HEADER.ImageBase
            for e in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
                dll = e.dll.decode()
                for i in e.imports:
                    nm = i.name.decode() if i.name else "#%d" % i.ordinal
                    tgt = "host"
                    if dll.lower() in lower:
                        tab = exports[dll.lower()]
                        key = nm if i.name else "#%d" % i.ordinal
                        if key not in tab:
                            sys.exit(f"{m}: {dll}!{nm} not exported")
                        tgt = "%08x" % tab[key]
                    else:
                        host.setdefault(dll.upper(), set()).add(nm)
                    f.write("%08x %s %s!%s %s\n" % (i.address, m, dll, nm, tgt))

    for m, pe in pes.items():
        with open(os.path.join(out, m), "wb") as f:
            f.write(pe.__data__)
    with open(os.path.join(out, "layout.txt"), "w") as f:
        for m, b, s, ep in layout:
            f.write("%s %08x %08x %08x\n" % (m, b, s, ep))
    # the same layout compiled into the runtime (copied next to the generated code): on the phone the loader reads the
    # user's own, original files and relocates them to these addresses; the timestamp checks it is the same build
    with open(os.path.join(out, "layout.inc"), "w") as f:
        for m, b, s, ep in layout:
            pe = pes[m]
            f.write('{"%s", 0x%08xu, 0x%08xu, 0x%08xu, 0x%08xu},\n' % (m, b, s, ep, pe.FILE_HEADER.TimeDateStamp))

    for m, b, s, ep in layout:
        print("%-28s %08x-%08x entry %08x" % (m, b, b + s, ep))
    print("images end at %#x" % nxt)
    print("host imports (the runtime implements these):")
    for d, names in sorted(host.items()):
        print("  %-14s %4d" % (d, len(names)))


if __name__ == "__main__":
    main()
