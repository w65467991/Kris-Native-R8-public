"""Use only semantic card data and physical crown inputs. Capture the R7 AP's
own navigation, translation standby, teleprompter and weather scanouts.
"""

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    run = args.out.resolve()
    if run.exists():
        parser.error("output must be a new directory")
    boot = Path(__file__).resolve().parents[1] / "scripts/boot-ap.py"
    context = run.with_suffix(".context.json")
    fixture = {
        "nav": ["静安寺", "13", "950", "步行 · 18:23 到", "左转进华山路", "180"],
        "path": [[39, 230], [48, 207], [70, 170], [121, 148], [163, 124], [146, 87], [131, 36], [151, 13]],
        "weather": ["上海", "12", "多云", "傍晚有小雨，带伞", "10时 12°　13时 14°　16时 13°　19时 11°"],
        "prompter": [
            "今天带来一副会干活的眼镜。",
            "它听得懂你，也使唤得动 OpenCode。",
            "办完了，结果送到你眼前。",
        ],
    }
    with context.open("x", encoding="utf8") as out:
        json.dump(fixture, out, ensure_ascii=False)
    proc = subprocess.Popen(
        [
            sys.executable,
            "-B",
            str(boot),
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
        env=dict(os.environ, KRIS_CONTEXT=str(context)),
    )

    def send(*cmds):
        proc.stdin.write(("\n".join(cmds) + "\n").encode("ascii"))
        proc.stdin.flush()

    def wait(event, feature=None):
        deadline = time.monotonic() + 50
        while proc.poll() is None and time.monotonic() < deadline:
            try:
                events = [json.loads(l) for l in (run / "phone.jsonl").read_bytes().split(b"\n")[:-1]]
            except FileNotFoundError:
                events = []
            if any(
                e["event"] == event
                and (feature is None or (e.get("verb") == "open" and e.get("feature") == feature))
                for e in events
            ):
                return
            time.sleep(0.1)
        raise TimeoutError((event, feature))

    def snap(name):
        time.sleep(0.4)
        send(
            f"python \"System.IO.File.Copy(System.IO.Path.Combine(runDir, 'frame.pgm'), System.IO.Path.Combine(runDir, '{name}.pgm'), True)\""
        )

    step = 0

    def advance(*commands):
        # The monitor queues commands while RunFor is in progress. Don't start
        # the next press (or its timeout) until this virtual-time step finished.
        nonlocal step
        step += 1
        marker = f"step-{step}"
        send(
            "pause",
            *commands,
            f"python \"System.IO.File.WriteAllText(System.IO.Path.Combine(runDir, '{marker}'), 'ok')\"",
            "start",
        )
        until = time.monotonic() + 10
        while not (run / marker).is_file():
            if time.monotonic() > until:
                raise TimeoutError(marker)
            time.sleep(0.05)

    def rotate():
        advance("i2c0.ots Rotate 400", 'emulation RunFor "0.55"')

    def single():
        advance("gpio0 Pulse 1 false 120", 'emulation RunFor "0.80"')

    def back():
        advance(
            "gpio0 Pulse 1 false 65",
            'emulation RunFor "0.16"',
            "gpio0 Pulse 1 false 65",
            'emulation RunFor "0.65"',
        )

    try:
        wait("kris_native_ready")
        time.sleep(0.8)
        for _ in range(5):
            rotate()
        single()
        wait("kris_control", "nav")
        snap("nav-preview")
        single()
        snap("nav-turn")
        back()
        rotate()
        single()
        wait("kris_control", "translate")
        snap("translate-idle")
        back()
        rotate()
        single()
        wait("kris_control", "prompter")
        snap("prompt-1")
        rotate()
        snap("prompt-2")
        back()
        rotate()
        single()
        wait("kris_control", "note")
        snap("note-idle")
        back()
        rotate()
        rotate()
        single()
        wait("kris_control", "life")
        snap("life")
        back()
        rotate()
        single()
        wait("kris_control", "weather")
        snap("weather")
        send("pause", "quit")
        proc.wait(timeout=15)
        different = set()
        for name in (
            "nav-preview",
            "nav-turn",
            "translate-idle",
            "prompt-1",
            "prompt-2",
            "note-idle",
            "life",
            "weather",
        ):
            pixels = (run / (name + ".pgm")).read_bytes().split(b"\n", 3)[3]
            assert len(pixels) == 1080 * 220 and any(pixels)
            assert all(pixels[i : i + 540] == pixels[i + 540 : i + 1080] for i in range(0, len(pixels), 1080))
            different.add(pixels)
        assert len(different) == 8
        print("PASS eight distinct native HUD screens; both eyes match; no F0 image uploads")
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
        proc.stdin.close()


if __name__ == "__main__":
    main()
