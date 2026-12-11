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

"""Give the assembled site's modules one deploy's URLs.

Usage: stamp_modules.py SITE_DIR VERSION

Adds ?v=VERSION to each script index.html loads and to every relative import
in the page's own modules (SITE_DIR/*.js), so a browser still holding a module
from the previous deploy never pairs it with this deploy's page.js. The
vendored ESP Web Tools modules import each other by content-hashed names and
change only with their pinned version.
"""

import re
import sys
from pathlib import Path

# Not vendor/: those modules keep the URLs ESP Web Tools imports them by.
IMPORT = re.compile(r"""((?:\bfrom|\bimport)\s*\(?\s*["'])(\.\.?/(?!vendor/)[^"'?#\s]+\.js)(["'])""")
SCRIPT = re.compile(r"""(<script\b[^>]*\bsrc=")([^":?#]+\.js)(")""")


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    site, version = Path(sys.argv[1]), sys.argv[2]
    if not re.fullmatch(r"[A-Za-z0-9._-]+", version):
        sys.exit(f"stamp_modules.py: {version!r} isn't a version for a URL")
    stamp = lambda m: f"{m[1]}{m[2]}?v={version}{m[3]}"
    for module in sorted(site.glob("*.js")):
        module.write_text(IMPORT.sub(stamp, module.read_text()))
    page = site / "index.html"
    page.write_text(SCRIPT.sub(stamp, page.read_text()))


if __name__ == "__main__":
    main()
