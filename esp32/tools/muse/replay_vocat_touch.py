#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. SPDX-License-Identifier: Apache-2.0
"""Replay a USB scans.csv through the board's C recognizer. Write comparison CSV to stdout."""
import argparse
import csv
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

MUSE = Path(__file__).resolve().parents[2] / "components/muse"
FIELDS = ("seq", "us", "raw_a", "raw_b", "bench_a", "bench_b")
RUNNER = r'''
#include "boards/vocat_touch_profile.h"
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    two_pad_gestures_t state = {0};
    uint32_t previous = 0, seq, raw[2], benchmark[2];
    int64_t us;
    int fields;
    while ((fields = scanf("%"SCNu32" %"SCNd64" %"SCNu32" %"SCNu32" %"SCNu32" %"SCNu32,
                           &seq, &us, raw, raw + 1, benchmark, benchmark + 1)) == 6) {
        muse_capacitive_frame_t frame;
        two_pad_update(&state, &vocat_pad_calibration, &two_pad_default_policy, raw, benchmark,
                       us, seq != previous + 1, &frame);
        previous = seq;
        unsigned mask = 0;
        for (unsigned i = 0; i < frame.count; ++i) mask |= 1u << frame.events[i];
        printf("%"PRIu32" %u %u %u %"PRIu32" %u\n", seq, state.calibrated, frame.began,
               frame.slider_held, frame.slider_position, mask);
    }
    return fields == EOF && !ferror(stdin) ? 0 : 1;
}
'''


def replay(source, output):
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryFile("w+") as scans, tempfile.TemporaryFile("w+") as result:
        source_c = Path(tmp) / "scan.c"
        source_c.write_text(RUNNER)
        binary = Path(tmp) / "replay"
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O2", "-I", str(MUSE),
                        str(source_c), str(MUSE / "boards/two_pad_gestures.c"), "-o", str(binary)], check=True)
        with source.open(newline="") as f:
            for row in csv.DictReader(f):
                print(*(int(row[key]) for key in FIELDS), file=scans)
        scans.seek(0)
        subprocess.run([binary], stdin=scans, stdout=result, check=True)
        result.seek(0)
        out = csv.writer(output)
        out.writerow(("label", "seq", "us", "recorded_events", "ready", "began", "touched", "position", "events"))
        with source.open(newline="") as f:
            for row in csv.DictReader(f):
                seq, *values = result.readline().split()
                if seq != row["seq"]:
                    raise ValueError("Replay sequence differs from capture")
                out.writerow((row["label"], seq, row["us"], row["events"], *values))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scans", type=Path)
    replay(parser.parse_args().scans, sys.stdout)
