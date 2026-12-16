"""Check a full ymir-qa capture and optionally compare a second run byte for byte."""

import argparse
import hashlib
import json
import struct
import wave
from pathlib import Path

MASK = (1 << 64) - 1


def require(condition, message):
    if not condition:
        raise ValueError(message)


def records(path):
    with path.open(encoding="utf-8") as stream:
        for line in stream:
            yield json.loads(line)


def digest(data):
    h = 1469598103934665603
    end = len(data) & ~7
    for word, in struct.iter_unpack("<Q", data[:end]):
        h = ((h ^ word) * 1099511628211) & MASK
    for byte in data[end:]:
        h = ((h ^ byte) * 1099511628211) & MASK
    return f"0x{h:016x}"


def simulation(root, meta):
    region, = meta["memory_regions"]
    base = int(region["guest_phys_base"], 0)
    pages = [*range(256), *range(0x5E00, 0x5F00)]
    deltas = records(root / "ram_deltas.jsonl")
    total = 0
    with (root / "ram4k_pages.bin").open("rb") as ram, (root / "audio.pcm").open("rb") as pcm, \
            wave.open(str(root / "audio.wav")) as wav:
        require(wav.getparams()[:3] == (2, 2, 44100), "bad SCSP format")
        require(struct.unpack("<8sII", ram.read(16)) == (b"PRAM4K01", 1, 1), "bad RAM header")
        timeline = records(root / "vblank_digests.jsonl")
        for vb in range(1, meta["vblanks_simulated"] + 1):
            row = next(timeline)
            info = row["ram4k"]
            start = ram.tell()
            require(row["vblank"] == vb and info["bin_offset"] == start, f"bad index at {vb}")
            frame, rid, mode, count, _ = struct.unpack("<IHHII", ram.read(16))
            require((frame, rid, mode) == (vb, 0, int(vb > 1)), f"bad packet at {vb}")
            if not mode:
                require(count == region["page_count"] == 0x5F00, "bad baseline length")
                hashes = list(struct.unpack(f"<{count}Q", ram.read(count * 8)))
                require(not any(hashes[256:0x5E00]), "nonzero unmapped hash")
                changed = pages
            else:
                changed = []
                for _ in range(count):
                    index, value = struct.unpack("<IQ", ram.read(12))
                    require(index in pages and value != hashes[index], f"invalid delta at {vb}")
                    hashes[index] = value
                    changed.append(index)
            require(len(changed) == info["dirty_pages"] and ram.tell() - start == info["bin_bytes"],
                    f"bad packet length at {vb}")
            for index in changed:
                delta = next(deltas)
                require((delta["vblank"], delta["page_index"], int(delta["address"], 0),
                         int(delta["page_fnv1a64"], 0)) == (vb, index, base + index * 4096, hashes[index]),
                        f"RAM JSON mismatch at {vb}")
            fold = 0
            for index in pages:
                shift = index % 64
                fold ^= ((hashes[index] << shift) | (hashes[index] >> (64 - shift))) & MASK
            require(fold == int(info["xor_fold_digest"], 0), f"RAM fold mismatch at {vb}")
            audio = row["audio"]
            n = audio["samples_this_vblank"]
            data = wav.readframes(n)
            total += n
            require(len(data) == n * 4 and data == pcm.read(n * 4) and total == audio["samples_total"]
                    and digest(data) == audio["pcm_fnv1a64"], f"audio mismatch at {vb}")
        require(not ram.read(1) and next(timeline, None) is None and next(deltas, None) is None, "trailing RAM data")
        require(not pcm.read(1) and total == wav.getnframes() == meta["audio_total_frames"], "bad audio length")


def video(root, meta):
    frame, draw, total = 1, 0, 0
    for row in records(root / "draws.jsonl"):
        require((row["vblank"], row["n"]) == (frame, draw), f"bad draw order at {frame}")
        if row["k"] == "present":
            frame += 1
            draw = 0
        else:
            xs, ys = zip(*row["coords"])
            require(row["bbox_px"] == [min(xs), min(ys), max(xs), max(ys)], f"bad bounds at {frame}")
            total += 1
            draw += 1
    require(frame - 1 == meta["vblanks_simulated"] and total == meta["draw_count"], "bad draw totals")
    name = f'frame_{meta["pass_dump_frame"]:06}'
    folder = root / "passes" / name
    report = json.loads((folder / "passes.json").read_text())
    require(len(report["passes"]) == 7, "expected six isolated layers and composite")
    for layer in report["passes"]:
        with (folder / layer["png"]).open("rb") as png:
            header = png.read(24)
            require(header[:8] == b"\x89PNG\r\n\x1a\n" and
                    struct.unpack(">II", header[16:]) == (report["width"], report["height"]), "bad pass PNG")
    require((folder / "pass_06.png").read_bytes() == (root / "frames" / (name + ".png")).read_bytes(),
            "composite differs from scanout")


def inventory(root):
    result = {}
    for path in root.rglob("*"):
        if path.is_file():
            with path.open("rb") as stream:
                result[path.relative_to(root)] = hashlib.file_digest(stream, "sha256").digest()
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("repeat", type=Path, nargs="?")
    args = parser.parse_args()
    meta = json.loads((args.root / "meta.json").read_text())
    require(meta["complete"] and not meta["dropped_events"], "incomplete capture")
    require({"audio", "draws", "ram_deltas", "passes"} <= set(meta["exports_enabled"]), "full capture required")
    simulation(args.root, meta)
    video(args.root, meta)
    if args.repeat:
        require(inventory(args.root) == inventory(args.repeat), "captures differ")
    print("Verified", meta["vblanks_simulated"], "vblanks")
