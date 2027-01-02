"""Round-trip synthetic video and silence through the public RKMedia muxer."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def ffmpeg(*args):
    return subprocess.check_output(["ffmpeg", "-nostdin", "-v", "error",
                                    "-xerror", "-threads", "1", *args])


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def decode(path, kind):
    fmt = "rawvideo" if kind == "video" else "s16le"
    sync = ["-fps_mode", "passthrough"] if kind == "video" else []
    return ffmpeg("-i", str(path), "-map", "0:" + kind[0],
                  *sync, "-threads", "1", "-f", fmt, "-")


def check(recording, codec, pixels):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_packets", "-show_streams", "-of",
        "json", str(recording)]))
    streams = info["streams"]
    require([s["codec_name"] for s in streams] == [codec, "aac"], streams)
    require(streams[0]["width"] == 160 and streams[0]["height"] == 96, streams)
    require(int(streams[1]["sample_rate"]) == 48000 and
            streams[1]["channels"] == 2, streams)
    v, a = [[float(p["pts_time"]) for p in info["packets"]
             if p["stream_index"] == index] for index in (0, 1)]
    require(len(v) == len(a) == 8, (recording, v, a))
    for times, step, offset in [(v, 1001 / 30000, 0), (a, 1024 / 48000, .1)]:
        for i, t in enumerate(times):
            require(abs(t - v[0] - offset - i * step) < .00004,
                    (recording, v, a))
    if recording.suffix == ".mp4":
        require(abs(float(streams[0]["duration"]) - 8 * 1001 / 30000) < .00004,
                (recording, streams[0]))
    require(decode(recording, "video") == pixels * 8, recording)
    require(decode(recording, "audio") == bytes(8 * 1024 * 2 * 2), recording)
    print(recording.name, "8 frames, 8192 stereo samples, audio +100 ms")


def main(exe, work):
    audio = work / "silence.aac"
    ffmpeg("-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo", "-frames:a",
           "1", "-c:a", "aac", "-f", "adts", str(audio))
    # Encoders may also emit a delayed packet while draining.
    adts = audio.read_bytes()
    length = ((adts[3] & 3) << 11) | (adts[4] << 3) | (adts[5] >> 5)
    require(adts[1] & 1 and 7 < length <= len(adts), audio)
    audio.write_bytes(adts[:length])
    for codec, encoder in [("h264", "libx264"), ("hevc", "libx265")]:
        video = work / ("frame." + codec)
        options = ["-x265-params", "pools=none:frame-threads=1:log-level=error"
                   ] if codec == "hevc" else []
        ffmpeg("-f", "lavfi", "-i", "testsrc2=s=160x96:r=30000/1001",
               "-frames:v", "1", "-c:v", encoder, "-threads", "1", *options,
               "-f", codec, str(video))
        pixels = decode(video, "video")
        require(len(pixels) == 160 * 96 * 3 // 2, video)
        if codec == "h264" and sys.argv[2:] == ["1"]:
            for mode in ("stop", "split", "queued"):
                folder = work / mode
                folder.mkdir()
                subprocess.run([exe, mode, str(video), str(folder)], check=True)
                expected = [6, 6] if mode == "split" else [8]
                recordings = sorted(folder.glob("*.mp4"))
                require(len(recordings) == len(expected), recordings)
                for path, frames in zip(recordings, expected):
                    require(decode(path, "video") == pixels * frames, path)
                    packets = json.loads(subprocess.check_output([
                        "ffprobe", "-v", "error", "-show_packets",
                        "-of", "json", str(path)]))["packets"]
                    times = [float(p["pts_time"]) for p in packets]
                    require(len(times) == frames and all(
                        abs(t - times[0] - i / 4) < 1e-5
                        for i, t in enumerate(times)), times)
                    print(mode, path.name, frames, "frames at 4 fps")
        for mode in ("file", "callback"):
            for fmt in ("mp4", "mpegts"):
                recording = work / (codec + "-" + mode + "." + fmt)
                subprocess.run([exe, codec, mode, fmt, str(video), str(audio),
                                str(recording)], check=True)
                check(recording, codec, pixels)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        main(sys.argv[1], Path(directory))
