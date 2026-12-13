"""Turns one game build's function name export (export_function_names.py, run in Ghidra) into the .ddnames file
Dump Diver's helper reads: the table and names packed with Windows' XPRESS Huffman compressor (RtlCompressBuffer).

python make_ddnames.py <export.tsv> <out.ddnames>

The export's first line is "#stamp<TAB>timestamp<TAB>image size" (hex, from the build's PE header); the helper only
uses a file whose stamp and image size match the running game. Every other line is "rva<TAB>size<TAB>name" (hex).
"""
import ctypes
import struct
import sys

MAGIC = 0x4E474444  # "DDGN"
VERSION = 1
XPRESS_HUFF = 4
ENGINE_MAXIMUM = 0x100


def pack(raw):
    ntdll = ctypes.WinDLL("ntdll")
    fmt = ctypes.c_ushort(XPRESS_HUFF | ENGINE_MAXIMUM)
    buffer_workspace, fragment_workspace = ctypes.c_ulong(), ctypes.c_ulong()
    if ntdll.RtlGetCompressionWorkSpaceSize(fmt, ctypes.byref(buffer_workspace), ctypes.byref(fragment_workspace)) < 0:
        raise SystemExit("RtlGetCompressionWorkSpaceSize failed")
    workspace = ctypes.create_string_buffer(buffer_workspace.value)
    out = ctypes.create_string_buffer(len(raw) + len(raw) // 8 + 4096)
    final = ctypes.c_ulong()
    status = ntdll.RtlCompressBuffer(fmt, raw, ctypes.c_ulong(len(raw)), out, ctypes.c_ulong(len(out)), ctypes.c_ulong(4096),
                                     ctypes.byref(final), workspace)
    if status < 0:
        raise SystemExit("RtlCompressBuffer failed: 0x%08X" % (status & 0xFFFFFFFF))
    return out.raw[:final.value]


def main():
    source, target = sys.argv[1], sys.argv[2]
    stamp = image = None
    functions = {}
    with open(source, encoding="utf-8") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if parts[0] == "#stamp":
                stamp, image = int(parts[1], 16), int(parts[2], 16)
                continue
            if len(parts) != 3 or not parts[2]:
                continue
            start, size = int(parts[0], 16), int(parts[1], 16)
            functions.setdefault(start, (size, parts[2]))
    if stamp is None:
        raise SystemExit("the export has no #stamp line")
    table, names, offsets = bytearray(), bytearray(), {}
    for start in sorted(functions):
        size, name = functions[start]
        if name not in offsets:
            offsets[name] = len(names)
            names += name.encode("utf-8") + b"\0"
        table += struct.pack("<III", start, size, offsets[name])
    raw = bytes(table + names)
    packed = pack(raw)
    header = struct.pack("<8I", MAGIC, VERSION, stamp, image, len(functions), len(raw), len(packed), 0)
    with open(target, "wb") as f:
        f.write(header + packed)
    print("%s: %d functions, %d bytes raw, %d packed (stamp %08X, image %X)" % (target, len(functions), len(raw), len(packed), stamp, image))


if __name__ == "__main__":
    main()
