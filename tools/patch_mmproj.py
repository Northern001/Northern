# Rename the vision projector type inside a Muse Glimmer 1.5 mmproj GGUF
# from "muse-glimmer-1.5" to "muse-glimmer" so older llama.cpp mtmd builds
# (which only know "muse-glimmer") can load it. Tensor data is copied unchanged.
# Usage: py -3 patch_mmproj.py <src mmproj.gguf> <dst mmproj.gguf>
import os
import struct
import sys

OLD = b"muse-glimmer-1.5"
NEW = b"muse-glimmer"
SIZES = {0: 1, 1: 1, 2: 2, 3: 2, 4: 4, 5: 4, 6: 4, 7: 1, 10: 8, 11: 8, 12: 8}


def _parse(path):
    f = open(path, "rb")
    magic = f.read(4)
    ver = struct.unpack("<I", f.read(4))[0]
    nt, nkv = struct.unpack("<QQ", f.read(16))
    info = []
    for _ in range(nkv):
        start = f.tell()
        klen = struct.unpack("<Q", f.read(8))[0]
        k = f.read(klen)
        t = struct.unpack("<I", f.read(4))[0]
        if t == 8:
            n = struct.unpack("<Q", f.read(8))[0]
            v = f.read(n)
        elif t == 9:
            et, n = struct.unpack("<IQ", f.read(12))
            if et == 8:
                for _ in range(n):
                    l = struct.unpack("<Q", f.read(8))[0]
                    f.read(l)
            else:
                f.read(SIZES[et] * n)
            v = None
        else:
            v = f.read(SIZES[t])
        info.append((k, t, v, start, f.tell()))
    kv_end = f.tell()
    for _ in range(nt):
        l = struct.unpack("<Q", f.read(8))[0]
        f.read(l)
        nd = struct.unpack("<I", f.read(4))[0]
        f.read(8 * nd + 12)
    ti_end = f.tell()
    f.close()
    return magic, ver, nt, info, kv_end, ti_end


def patch(src, dst):
    magic, ver, nt, info, kv_end, ti_end = _parse(src)
    align = 32
    for k, t, v, s, e in info:
        if k == b"general.alignment" and t == 4:
            align = struct.unpack("<I", v)[0]
    data_start = (ti_end + align - 1) // align * align
    hdr = open(src, "rb").read(data_start)
    target = None
    for k, t, v, s, e in info:
        if k == b"clip.vision.projector_type" and t == 8:
            target = (k, v, s, e)
    if not target:
        raise SystemExit("clip.vision.projector_type not found in " + src)
    k, v, s, e = target
    if v == NEW:
        print("already muse-glimmer, nothing to do")
        return
    if v != OLD:
        raise SystemExit("unexpected projector type: %r" % v)
    new_entry = struct.pack("<Q", len(k)) + k + struct.pack("<I", 8) + struct.pack("<Q", len(NEW)) + NEW
    new_hdr = hdr[:s] + new_entry + hdr[e:ti_end]
    new_data_start = (len(new_hdr) + align - 1) // align * align
    new_hdr += b"\x00" * (new_data_start - len(new_hdr))
    with open(dst, "wb") as w:
        w.write(new_hdr)
        with open(src, "rb") as r:
            r.seek(data_start)
            while True:
                b = r.read(32 * 1024 * 1024)
                if not b:
                    break
                w.write(b)
    print("wrote %s (%d bytes, projector_type: %s -> %s)" % (dst, os.path.getsize(dst), OLD.decode(), NEW.decode()))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: py -3 patch_mmproj.py <src mmproj.gguf> <dst mmproj.gguf>")
    patch(sys.argv[1], sys.argv[2])
