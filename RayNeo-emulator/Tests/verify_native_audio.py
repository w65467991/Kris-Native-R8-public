"""Drive the independent NuttX AP's crown, DSP, RNLink and companion.

--voice is opt-in and uses a real Qwen workspace; default is local recording.
Supply a synthetic 16 kHz mono PCM fixture in RAYNEO_MIC_PCM. No physical BLE.
"""

import argparse
import json
import os
import subprocess
import sys
import time
import wave
from pathlib import Path

BOOT = Path(__file__).resolve().parents[1] / "scripts/boot-ap.py"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--voice", action="store_true")
    parser.add_argument(
        "--task", action="store_true", help="confirm a real OpenCode tool request with the emulated crown"
    )
    args = parser.parse_args()
    if args.task:
        args.voice = True
    run = args.out.resolve()
    if run.exists() or not Path(os.environ.get("RAYNEO_MIC_PCM", "")).is_file():
        parser.error("use a new output and a PCM fixture")
    proc = subprocess.Popen(
        [
            sys.executable,
            "-B",
            str(BOOT),
            str(args.image.resolve()),
            "--live",
            "--phone-python",
            sys.executable,
            "--lab-ble",
            "--lab-native",
            "--output",
            str(run),
        ],
        stdin=subprocess.PIPE,
    )

    def send(command):
        proc.stdin.write((command + "\n").encode("ascii"))
        proc.stdin.flush()

    def wait(name, timeout=35):
        deadline = time.monotonic() + timeout
        path = run / "phone.jsonl"
        while proc.poll() is None and time.monotonic() < deadline:
            if path.is_file():
                for row in path.read_bytes().split(b"\n")[:-1]:
                    e = json.loads(row)
                    if e["event"] in ("phone_error", "kris_service_failed"):
                        raise RuntimeError(str(e))
                    if e["event"] == name:
                        return
            time.sleep(0.1)
        raise TimeoutError(name)

    def save(name):
        send(
            f"python \"System.IO.File.Copy(System.IO.Path.Combine(runDir, 'frame.pgm'), System.IO.Path.Combine(runDir, '{name}.pgm'), True)\""
        )

    try:
        wait("kris_native_ready", 55)
        time.sleep(0.6)
        save("home")
        if args.voice:
            send("gpio0 Pulse 1 false 1100")
            wait("kris_live_ready", 28)
            wait("kris_dsp_audio", 15)
            wait("kris_input_transcript", 30)
            wait("kris_reply_caption", 20)
            time.sleep(1)
            save("reply")
            if args.task:
                wait("kris_question", 35)
                time.sleep(0.5)
                save("question")
                send("gpio0 Pulse 1 false 100")
                wait("kris_task_returned", 150)
                time.sleep(0.7)
                save("task-result")
        else:
            for step in range(9):
                send("i2c0.ots Rotate 400")
                time.sleep(0.4)
                if step in (0, 4, 8):
                    save(f"apps-{step // 4 + 1}")
            send("gpio0 Pulse 1 false 120")
            time.sleep(0.6)
            send("gpio0 Pulse 1 false 120")
            wait("kris_dsp_audio", 15)
            time.sleep(3)
            save("recording")
            send("gpio0 Pulse 1 false 120")
            time.sleep(0.5)
        # Long holds are not double clicks. End by two explicit short gestures
        # separated in virtual time (pause to remove wall-clock speed variance).
        send("pause")
        send("gpio0 Pulse 1 false 65")
        send('emulation RunFor "0.160"')
        send("gpio0 Pulse 1 false 65")
        send('emulation RunFor "0.220"')
        send("start")
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            events = [json.loads(l) for l in (run / "phone.jsonl").read_bytes().split(b"\n")[:-1]]
            if any(
                e.get("verb") == "stop" or (e.get("verb"), e.get("feature")) == ("voice", "stop")
                for e in events
            ):
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("AP did not release the capture")
        files = list((run / "kris-records").glob(("reply" if args.voice else "record") + "-*.wav"))
        assert len(files) == 1, files
        deadline = time.monotonic() + 8
        while True:
            with wave.open(str(files[0])) as clip:
                rate = clip.getframerate()
                audio = clip.readframes(clip.getnframes())
            if len(audio) > 5000 and any(audio):
                break
            if time.monotonic() >= deadline:
                raise RuntimeError("no recorded samples")
            time.sleep(0.1)
        assert rate == (24000 if args.voice else 16000)
        print(
            "PASS", "Qwen duplex" if args.voice else "local capture", "audio bytes", len(audio), "rate", rate
        )
    finally:
        if proc.poll() is None:
            try:
                send("quit")
                proc.wait(timeout=12)
            except (OSError, subprocess.TimeoutExpired):
                proc.terminate()
                proc.wait(timeout=10)
        proc.stdin.close()


if __name__ == "__main__":
    main()
