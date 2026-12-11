"""
Pre-build: refresh version.h (APP_VERSION) on every build.

CMakeLists.txt writes version.h with `git describe` only when CMake
configures. Under PlatformIO an ordinary `pio run` doesn't re-configure, so
APP_VERSION (shown on the display, and published as apparatus/connection
fw_version) went stale: e.g. built at 4bb5a89 while version.h still said
v3.1.10-13-g2c25b3b-dirty (issue #26).

This runs before every build and rewrites $BUILD_DIR/version.h -- the same
file CMake writes -- only when the value changed, so an unchanged build
recompiles nothing.
"""

import os
import subprocess

Import("env")


def git_version(project_dir):
    try:
        out = subprocess.run(
            ["git", "describe", "--tags", "--always", "--dirty"],
            cwd=project_dir, capture_output=True, text=True, timeout=10)
        version = out.stdout.strip()
        return version if out.returncode == 0 and version else "unknown"
    except Exception:
        return "unknown"


def update_version_header():
    project_dir = env.subst("$PROJECT_DIR")
    build_dir = env.subst("$BUILD_DIR")
    header = os.path.join(build_dir, "version.h")

    version = git_version(project_dir)
    content = '#pragma once\n#define APP_VERSION "%s"\n' % version

    try:
        with open(header, "r") as f:
            if f.read() == content:
                return  # unchanged: don't touch it, nothing recompiles
    except OSError:
        pass

    os.makedirs(build_dir, exist_ok=True)
    with open(header, "w") as f:
        f.write(content)
    print("version.h: APP_VERSION = %s" % version)


update_version_header()
