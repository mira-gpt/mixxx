import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from melody_analysis import analyze


def identity(path):
    info = path.stat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError("not a regular track")
    return [info.st_size, info.st_mtime_ns]


def cache_track(track, grid):
    source = identity(track)
    target = Path(str(track) + ".mixxx.json")
    grid = grid if len(grid) >= 5 else []
    key = hashlib.sha256(b"contour-v2:" + json.dumps(grid).encode()).hexdigest()
    previous = None
    if target.is_symlink():
        raise ValueError("refusing symlink")
    if target.exists():
        previous = identity(target)
        if previous[0] > 16 * 1024 * 1024:
            raise ValueError("existing analysis too large")
        existing = json.loads(target.read_bytes())
        cache = existing.get("deck_melody_cache")
        if not cache:
            return "external"
        if (cache.get("source") == source and cache.get("grid") == key
                and existing.get("version") == 1 and isinstance(existing.get("notes"), list)):
            return "cached"

    beats = [us / 1_000_000 for us in grid] if grid else None
    result = analyze(track, 0, 0.08, bars=True, beat_grid=beats)
    result["deck_melody_cache"] = {"source": source, "grid": key}
    payload = json.dumps(result, separators=(",", ":"), allow_nan=False).encode()
    if len(payload) > 16 * 1024 * 1024:
        raise ValueError("analysis exceeds player limit")
    out = tempfile.NamedTemporaryFile(dir=track.parent, delete=False)
    temp = Path(out.name)
    try:
        with out:
            out.write(payload)
            os.fchmod(out.fileno(), 0o640)
        if identity(track) != source:
            raise ValueError("track changed during analysis")
        if previous is None:
            os.link(temp, target)
        elif identity(target) == previous:
            os.replace(temp, target)
        else:
            raise ValueError("analysis changed during scan")
    finally:
        temp.unlink(missing_ok=True)
    return "created"


if __name__ == "__main__":
    os.nice(10)
    os.environ["OPENBLAS_NUM_THREADS"] = "1"
    os.environ["OMP_NUM_THREADS"] = "1"
    try:
        print("Deck melody:", cache_track(Path(sys.argv[1]), json.load(sys.stdin)))
    except (OSError, ValueError, RuntimeError, ImportError) as error:
        sys.exit(f"Deck melody: {error}")
