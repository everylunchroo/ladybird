#!/usr/bin/env python3
#
# Copyright (c) 2026-present, the Ladybird developers.
#
# SPDX-License-Identifier: BSD-2-Clause

import json
import pathlib
import subprocess
import sys
import tempfile
import zipfile

# Where the graphics driver takes long to start, as it does on some Windows computers, so does the browser.
TIMEOUT_IN_SECONDS = 60

MANIFEST = {"manifest_version": 3, "name": "Not signed", "version": "1"}


def installed_lists(profile):
    return [path.read_text(encoding="utf-8") for path in profile.rglob("InstalledExtensions.json")]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        profile = pathlib.Path(directory) / "profile"
        package = pathlib.Path(directory) / "not-signed.zip"
        with zipfile.ZipFile(package, "w") as archive:
            archive.writestr("manifest.json", json.dumps(MANIFEST))

        browser = [sys.argv[1], "--profile-path", str(profile), "--headless=text"]

        # A headless browser may run next to the one that owns the profile, so it installs nothing. It says so and
        # starts all the same.
        result = subprocess.run(
            [*browser, "--install-extension", str(package), "data:text/html,headless"],
            capture_output=True,
            timeout=TIMEOUT_IN_SECONDS,
            text=True,
        )
        assert result.stdout == "headless\n", result
        assert "Unable to install the extension" in result.stderr, result
        assert not any("Not signed" in text for text in installed_lists(profile)), installed_lists(profile)
