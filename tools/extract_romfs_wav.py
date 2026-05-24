#!/usr/bin/env python3
import re
import sys

def extract(romfs_c, outdir, cname, fname):
    with open(romfs_c, "r", encoding="utf-8", errors="ignore") as f:
        text = f.read()
    pat = r"static const rt_uint8_t _romfs_root_%s\[\] = \{([^}]+)\};" % cname
    m = re.search(pat, text, re.S)
    if not m:
        print("missing", cname)
        return 1
    body = m.group(1)
    nums = [int(x.strip(), 0) for x in body.split(",") if x.strip()]
    data = bytes(nums)
    out = outdir + "/" + fname
    with open(out, "wb") as wf:
        wf.write(data)
    print(fname, len(data), data[:4])
    return 0

if __name__ == "__main__":
    romfs_c = sys.argv[1]
    outdir = sys.argv[2]
    extract(romfs_c, outdir, "ding_wav", "ding.wav")
    extract(romfs_c, outdir, "power_on_wav", "power_on.wav")
