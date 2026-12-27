"""Convert SingleStepTests/8088 v2 JSON vectors into the compact binary format
read by cpu_vectors.cpp.

usage: convert_vectors.py <v2 directory> <output file> [tests per opcode]

Files may be truncated (e.g. fetched with an HTTP range request); every
complete test case in them is used.
"""
import json
import pathlib
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor

REGS = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "es", "cs", "ss", "ds", "ip", "flags"]


def cases(path, limit):
    text = zlib.decompressobj(31).decompress(path.read_bytes()).decode("ascii", "ignore")
    decoder = json.JSONDecoder()
    pos = text.index("[") + 1
    for _ in range(limit):
        while pos < len(text) and text[pos] in " \r\n\t,":
            pos += 1
        try:
            case, pos = decoder.raw_decode(text, pos)
        except ValueError:
            return
        yield case


def convert(job):
    path, mask, limit = job
    out = bytearray()
    count = 0
    for case in cases(path, limit):
        first, last = case["initial"], case["final"]
        final_regs = {**first["regs"], **last["regs"]}
        out += struct.pack("<14H", *(first["regs"][r] for r in REGS))
        out += struct.pack("<14H", *(final_regs[r] for r in REGS))
        out += struct.pack("<H", len(case["cycles"]))
        for ram in (first["ram"], last["ram"]):
            out += struct.pack("<H", len(ram))
            for addr, value in ram:
                out += struct.pack("<IB", addr, value)
        count += 1
    name = path.name.split(".")[0].encode()
    return struct.pack("<8sHI", name, mask, count) + out


def main():
    source, output = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 1000
    meta = json.loads((source / "metadata.json").read_text())["opcodes"]
    jobs = []
    for path in sorted(source.glob("*.json.gz")):
        parts = path.name.split(".")
        info = meta[parts[0]]
        if len(parts) == 4:
            info = {**info, **info["reg"][parts[1]]}
        if info.get("status") in ("prefix", "fpu"):
            continue
        jobs.append((path, info.get("flags-mask", 0xFFFF), limit))
    with ProcessPoolExecutor() as pool, output.open("wb") as f:
        f.write(b"FB88" + struct.pack("<I", len(jobs)))
        for (path, _, _), blob in zip(jobs, pool.map(convert, jobs)):
            # Re-label group opcodes as e.g. "F7.4".
            label = ".".join(path.name.split(".")[:-2]).encode()
            f.write(struct.pack("<8s", label) + blob[8:])


if __name__ == "__main__":
    main()
