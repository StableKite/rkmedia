"""Verify the MP4 produced by the bound VENC and MUXER channels."""
from fractions import Fraction
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def check(recording):
    probe = json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-show_packets', '-show_streams',
        '-of', 'json', str(recording)]))
    streams = probe['streams']
    require(len(streams) == 1 and streams[0]['codec_name'] == 'h264', streams)
    video = streams[0]
    require((video['width'], video['height']) == (320, 240), video)
    packets = probe['packets']
    require(len(packets) == 12, len(packets))
    step = Fraction(video['time_base'])
    for i, packet in enumerate(packets):
        delta = (packet['pts'] - packets[0]['pts']) * step
        require(delta == Fraction(i, 25), (i, delta))
        if i in (0, 6):
            require('K' in packet['flags'], packet)
    raw = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-threads', '1',
        '-c:v', 'h264', '-i', str(recording), '-fps_mode', 'passthrough',
        '-pix_fmt', 'yuv420p', '-threads', '1', '-f', 'rawvideo', '-'])
    pixels = 320 * 240
    require(len(raw) == pixels * 3 // 2 * 12, len(raw))
    for i in range(12):
        start = i * pixels * 3 // 2
        y = raw[start:start + pixels]
        level = 32 + 12 * i
        require(min(y) > level - 5 and max(y) < level + 5, (i, min(y), max(y)))
    print('PASS VENC to MP4, 12 decoded H.264 frames, 25 fps, 2 IDRs, all luma samples')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        for mode, flags in [('single', []), ('callback', ['--callback'])]:
            path = Path(tmp) / (mode + '.mp4')
            subprocess.run([sys.argv[1], str(path), *flags], check=True)
            check(path)
