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

"""Sanitizers for compiled host harnesses.

HOST_SANITIZERS picks them (default address,undefined). Empty builds without
any, for a host with no sanitizer runtimes. Every host harness takes its
sanitizer flags from here (test_host_sanitizers keeps it so); a shell or CMake
one runs this file, which prints them.
"""
import os
import sys


def sanitizers() -> str:
    return os.environ.get("HOST_SANITIZERS", "address,undefined")


def sanitizer_flags(*extra: str, kinds: str = "") -> list[str]:
    """The compile and link flags, with EXTRA (such as -fno-sanitize-recover=all) only when sanitizers are on.
    KINDS (such as thread) replaces HOST_SANITIZERS' choice for a harness that needs its own; an empty
    HOST_SANITIZERS still builds it without any."""
    chosen = sanitizers() and (kinds or sanitizers())
    return [f"-fsanitize={chosen}", "-fno-omit-frame-pointer", *extra] if chosen else []


if __name__ == "__main__":   # for a shell or CMake harness: the flags, with ARGV's extras, on one line
    print(" ".join(sanitizer_flags(*sys.argv[1:])))
