#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Headless smoke and deterministic framebuffer tests for the UI simulator."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

WIDTH = HEIGHT = 412
HERE = Path(__file__).resolve().parent
SCENARIOS = tuple(sorted((HERE / "scenarios").glob("*.txt")))


def read_ppm(path: Path) -> bytes:
    raw = path.read_bytes()
    header = f"P6\n{WIDTH} {HEIGHT}\n255\n".encode()
    assert raw.startswith(header), f"{path}: wrong PPM header"
    pixels = raw[len(header) :]
    assert len(pixels) == WIDTH * HEIGHT * 3, f"{path}: truncated framebuffer"
    assert len(set(pixels)) > 8, f"{path}: framebuffer has too few colours"
    return pixels


def render(binary: Path, scenario: Path, output: Path) -> tuple[str, subprocess.CompletedProcess[str]]:
    env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"}
    proc = subprocess.run(
        [
            str(binary),
            "--headless",
            "--scenario",
            str(scenario),
            "--run-ms",
            "200",
            "--screenshot",
            str(output),
        ],
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=30,
    )
    assert proc.returncode == 0, f"{scenario.name}:\n{proc.stdout}\n{proc.stderr}"
    pixels = read_ppm(output)
    return hashlib.sha256(pixels).hexdigest(), proc


def lit(pixels: bytes, x0: int, y0: int, x1: int, y1: int) -> int:
    """Pixels brighter than black inside the box."""
    n = 0
    for y in range(y0, y1):
        for x in range(x0, x1):
            i = (y * WIDTH + x) * 3
            if max(pixels[i : i + 3]) > 24:
                n += 1
    return n


def check_turn_dot(binary: Path, tmp: Path) -> None:
    """On a screen without Muse a turn's thinking shows a breathing
    #E07BFF dot and responding a #6FF0BF one, top center inside the ring
    (412 px: ring 9, gap 4, radius 7: center (206, 20)); nothing where
    Muse shows it (the home)."""
    cx, cy, r = WIDTH // 2, 20, 7
    box = (cx - r - 2, cy - r - 2, cx + r + 2, cy + r + 2)
    base = "wifi=connected\nble=connected\npaired=true\nbattery=72\nclock=10:09\n"

    def shot(name: str, extra: str) -> bytes:
        path = tmp / f"dot_{name}.txt"
        path.write_text(base + extra + "advance=900\n")
        render(binary, path, tmp / f"dot_{name}.ppm")
        return read_ppm(tmp / f"dot_{name}.ppm")

    def center(pixels: bytes) -> tuple[int, int, int]:
        i = (cy * WIDTH + cx) * 3
        return pixels[i], pixels[i + 1], pixels[i + 2]

    def like(rgb: tuple[int, int, int], want: int) -> bool:
        """rgb is want, faded toward black (the breath at any step over black)."""
        w = ((want >> 16) & 255, (want >> 8) & 255, want & 255)
        k = max(rgb) / max(w)
        return k >= 0.45 and all(abs(rgb[i] - w[i] * k) <= 16 for i in range(3))

    thinking = shot("thinking", "face=thinking\npage=settings\n")
    assert like(center(thinking), 0xE07BFF), f"settings: thinking dot {center(thinking)}"
    speaking = shot("speaking", "face=speaking\npage=settings\n")
    assert like(center(speaking), 0x6FF0BF), f"settings: responding dot {center(speaking)}"
    for face in ("thinking", "speaking"):
        assert lit(shot(f"home_{face}", f"face={face}\n"), *box) == 0, f"home: Muse shows {face}, no dot"


def check_options_after_fold(binary: Path, tmp: Path) -> None:
    """After a tap outside folds a question to Options, the next options= entry opens its own picker, even with the
    same answers: each entry is a question of its own message, as Muse sends them."""
    first = "face=idle\nspeaker=false\noptions=Pasta|Salad\nadvance=400\ntap=206,20\nadvance=400\n"
    folded = tmp / "options-folded.txt"
    folded.write_text(first + "advance=400\n")   # the same time, with no new question
    again = tmp / "options-again.txt"
    again.write_text(first + "options=Pasta|Salad\nadvance=400\n")
    plain, _ = render(binary, folded, tmp / "options-folded.ppm")
    asked, _ = render(binary, again, tmp / "options-again.ppm")
    assert plain != asked, "the next options= entry after a folded question drew no picker"


def check_wg1200_board(binary: Path, tmp: Path) -> None:
    """MUSE_SIM_BOARD=wg1200 renders the WeatherXM WG1200's 480 x 480 square
    panel: the home is drawn, and the same twice."""
    side = 480
    scenario = tmp / "wg1200.txt"
    scenario.write_text("face=idle\nwifi=connected\nble=connected\npaired=true\nbattery=72\nclock=10:09\nadvance=900\n")
    env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy", "MUSE_SIM_BOARD": "wg1200"}
    header = f"P6\n{side} {side}\n255\n".encode()
    shots = []
    for n in (1, 2):
        output = tmp / f"wg1200-{n}.ppm"
        proc = subprocess.run(
            [str(binary), "--headless", "--scenario", str(scenario), "--run-ms", "200", "--screenshot", str(output)],
            env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
        )
        assert proc.returncode == 0, f"wg1200:\n{proc.stdout}\n{proc.stderr}"
        raw = output.read_bytes()
        assert raw.startswith(header), "wg1200: not a 480 x 480 screenshot"
        pixels = raw[len(header):]
        assert len(pixels) == side * side * 3, "wg1200: truncated framebuffer"
        assert len(set(pixels)) > 8, "wg1200: framebuffer has too few colours"
        shots.append(pixels)
    assert shots[0] == shots[1], "wg1200: framebuffer is not deterministic"


def check_rotation_hold(binary: Path, tmp: Path) -> None:
    """The StopWatch's Settings > Display > Rotation: a finger held on the popup's "Restart to rotate" while a setup
    card, a pairing code, a dark screen or a dark screen's passcode lock comes up saves nothing when it lifts; held
    with nothing coming up, it saves the row."""
    covers = {"nothing": "", "a setup card": "link=confirm\n", "a pairing code": "passkey=123456\n",
              "a dark screen": "asleep=true\n", "the passcode lock": "passcode=1234\nasleep=true\n"}
    env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy", "MUSE_SIM_BOARD": "stopwatch"}
    for name, cover in covers.items():
        scenario = tmp / "rotation-hold.txt"
        scenario.write_text("paired=true\npage=settings/display\nadvance=300\npress=rot.2\nadvance=300\n"
                            "hold=rot.confirm\n" + cover + "advance=400\nstroke=up\nadvance=400\ndump=1\n")
        proc = subprocess.run([str(binary), "--headless", "--scenario", str(scenario), "--run-ms", "50"],
                              env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        assert proc.returncode == 0, f"rotation hold, {name}:\n{proc.stdout}\n{proc.stderr}"
        assert "@hold rot.confirm\n" in proc.stdout, f"rotation hold, {name}: no popup\n{proc.stdout}"
        want = "@settings_writes 1" if name == "nothing" else "@settings_writes 0"
        assert want in proc.stdout, f"rotation hold, {name}: wanted {want}\n{proc.stdout}"


def scenario_out(binary: Path, tmp: Path, board: str | None, lines: str, env_more: dict | None = None) -> str:
    """The scenario's @ lines, run on a board (None: the default Watcher)."""
    scenario = tmp / "held.txt"
    scenario.write_text(lines)
    env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy", **(env_more or {})}
    if board:
        env["MUSE_SIM_BOARD"] = board
    proc = subprocess.run([str(binary), "--headless", "--scenario", str(scenario), "--run-ms", "50"],
                          env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
    assert proc.returncode == 0, f"{lines}\n{proc.stdout}\n{proc.stderr}"
    return proc.stdout


def check_held_touch(binary: Path, tmp: Path) -> None:
    """A finger held when a card comes up presses nothing it didn't start on when it lifts. On the StopWatch, a
    finger on the passcode keypad's Cancel (233,264) when the setup prompt comes up over it: the keypad stays (a tap
    there closes it). On the Watcher, a second press on Settings > Bluetooth > Reset pairing held when the setup
    prompt comes up: no reset (two taps reset)."""
    keypad = "paired=true\npasscode=1234\npasslock=true\nadvance=300\ntap=233,300\nadvance=400\n"
    held = scenario_out(binary, tmp, "stopwatch", keypad + "stroke=233,264\nlink=confirm\nadvance=400\nstroke=up\n"
                        "advance=400\nlink=online\nadvance=400\ndump=all\n")
    assert "@label Enter passcode\n" in held, f"held on Cancel under the setup prompt: the keypad closed\n{held}"
    tapped = scenario_out(binary, tmp, "stopwatch", keypad + "tap=233,264\nadvance=400\ndump=all\n")
    assert "@label Enter passcode\n" not in tapped, f"a tap on Cancel left the keypad up\n{tapped}"
    reset = "paired=true\npage=settings/bluetooth\nadvance=300\npress=link.reset\nadvance=200\n"
    held = scenario_out(binary, tmp, None, reset + "hold=link.reset\nlink=confirm\nadvance=400\nstroke=up\n"
                        "advance=300\ndump=1\n")
    assert "@hold link.reset\n" in held and "@label Tap again to reset\n" in held, f"held under a card: reset\n{held}"
    tapped = scenario_out(binary, tmp, None, reset + "press=link.reset\nadvance=300\ndump=1\n")
    assert "@label Resetting...\n" in tapped, f"two taps on Reset pairing didn't reset\n{tapped}"


def check_call_wake_tap(binary: Path, tmp: Path) -> None:
    """In a Live call, a finger held on the face as the screen goes dark, lifted, then a tap that wakes it: the tap
    changes no volume (it doesn't end a swipe begun by the held finger). A swipe up the face does."""
    call = "paired=true\ncall=asked\ncall=live\nadvance=600\n"
    woke = scenario_out(binary, tmp, None, call + "stroke=200,300\nadvance=200\nasleep=true\nadvance=300\nstroke=up\n"
                        "advance=200\ntap=200,200\nadvance=400\ndump=1\n")
    assert "@settings_writes 0\n" in woke, f"a wake tap after a held finger changed the volume\n{woke}"
    swiped = scenario_out(binary, tmp, None, call + "stroke=200,300;200,250;200,200;up\nadvance=400\ndump=1\n")
    assert "@settings_writes 0\n" not in swiped, f"a swipe up changed no volume\n{swiped}"


def check_left_page_controls(binary: Path, tmp: Path) -> None:
    """Back from Settings > Bluetooth frees the page: its Reset pairing is no control to press any more. A
    sanitizer build fills freed memory, so a control still pointing into the page fails the run."""
    fill = {"ASAN_OPTIONS": ":".join(filter(None, [os.environ.get("ASAN_OPTIONS", ""),
                                                   "free_fill_byte=190", "max_free_fill_size=4096"]))}
    out = scenario_out(binary, tmp, None, "paired=true\npage=settings/bluetooth\nadvance=300\npress=back\n"
                       "advance=400\npress=link.reset\nadvance=100\ndump=1\n", fill)
    assert "@press back\n" in out and "@press link.reset: not on the screen now\n" in out, out


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve()
    assert binary.is_file(), binary
    assert SCENARIOS, "no simulator scenarios found"

    with tempfile.TemporaryDirectory(prefix="muse-simulator-test-") as tmp:
        tmp_path = Path(tmp)
        hashes: dict[str, str] = {}
        for scenario in SCENARIOS:
            first, _ = render(binary, scenario, tmp_path / f"{scenario.stem}-1.ppm")
            second, _ = render(binary, scenario, tmp_path / f"{scenario.stem}-2.ppm")
            assert first == second, f"{scenario.name}: framebuffer is not deterministic"
            hashes[scenario.stem] = first

        assert len(set(hashes.values())) == len(hashes), f"scenarios rendered identically: {hashes}"

        check_turn_dot(binary, tmp_path)
        check_wg1200_board(binary, tmp_path)
        check_options_after_fold(binary, tmp_path)
        check_rotation_hold(binary, tmp_path)
        check_held_touch(binary, tmp_path)
        check_left_page_controls(binary, tmp_path)
        check_call_wake_tap(binary, tmp_path)

        # Showing shutdown must not lock subsequent preview state selections.
        after_off = tmp_path / "after-off.txt"
        after_off.write_text("face=off\n" + (HERE / "scenarios/listening.txt").read_text())
        recovered, _ = render(binary, after_off, tmp_path / "after-off.ppm")
        assert recovered == hashes["listening"], "Off prevented the next preview state"

        # Drawing a second image over an undismissed image after idle sleep must
        # wake the display and replace the canvas instead of staying behind the
        # black sleep cover.
        awake_img = tmp_path / "awake-img.txt"
        awake_img.write_text("face=idle\nimage=1080e0\n")
        expected_img, _ = render(binary, awake_img, tmp_path / "awake-img.ppm")
        assert expected_img != hashes["idle"], "image draw did not cover the face"

        asleep_img = tmp_path / "asleep-img.txt"
        asleep_img.write_text("face=idle\nimage=e02010\nadvance=50\nasleep=true\n")
        raw_asleep = tmp_path / "asleep-img.ppm"
        env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"}
        proc = subprocess.run(
            [str(binary), "--headless", "--scenario", str(asleep_img),
             "--run-ms", "50", "--screenshot", str(raw_asleep)],
            env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
        )
        assert proc.returncode == 0, f"asleep-img:\n{proc.stdout}\n{proc.stderr}"
        header = f"P6\n{WIDTH} {HEIGHT}\n255\n".encode()
        assert set(raw_asleep.read_bytes()[len(header):]) == {0}, "sleep cover was not black"

        rewake_img = tmp_path / "rewake-img.txt"
        rewake_img.write_text(
            "face=idle\nimage=e02010\nadvance=50\nasleep=true\nadvance=50\nimage=1080e0\n"
        )
        woken_img, _ = render(binary, rewake_img, tmp_path / "rewake-img.ppm")
        assert woken_img == expected_img, "repeat image draw did not wake the sleeping display"

        invalid = tmp_path / "invalid.txt"
        for setting in ("face=definitely-not-a-mode", "level=nan"):
            invalid.write_text(f"{setting}\n")
            proc = subprocess.run(
                [str(binary), "--headless", "--scenario", str(invalid)],
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=10,
            )
            assert proc.returncode == 2
            assert "unsupported or invalid setting" in proc.stderr

    for name, digest in sorted(hashes.items()):
        print(f"{name}: {digest}")


if __name__ == "__main__":
    main()
