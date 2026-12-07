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
any, for a host with no sanitizer runtimes.
"""
import os


def sanitizers() -> str:
    return os.environ.get("HOST_SANITIZERS", "address,undefined")


def sanitizer_flags(*extra: str) -> list[str]:
    """The compile and link flags, with EXTRA (such as -fno-sanitize-recover=all) only when sanitizers are on."""
    chosen = sanitizers()
    return [f"-fsanitize={chosen}", "-fno-omit-frame-pointer", *extra] if chosen else []
