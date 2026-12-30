#!/usr/bin/env python3
"""Applies the overlay and every patch stack to the pinned upstream sources.

Fetches only the upstream files the stacks touch, so a patch that no longer
applies fails in minutes and not after a Chromium checkout. Brave's own patches
for those files are applied first, as Brave's sync does before ours.

It compiles nothing and runs no GN.
"""

import argparse
import concurrent.futures
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

BRAVE_URL = "https://github.com/brave/brave-core.git"
TARGET = re.compile(r"^diff --git a/(\S+) b/(\S+)$", re.MULTILINE)


def git(directory, *arguments, check=True):
    command = ["git", "-c", "core.autocrlf=false", "-c", "core.longpaths=true",
               "-c", "windows.appendAtomically=false", "-C", str(directory), *arguments]
    result = subprocess.run(command, capture_output=True, text=True, errors="replace")
    if check and result.returncode:
        sys.exit(f"{' '.join(command)}\n{result.stderr}")
    return result


def targets(patch):
    text = patch.read_text(encoding="utf-8", errors="replace")
    return {path for pair in TARGET.findall(text) for path in pair}


def clone_brave(directory, tag):
    directory.mkdir(parents=True, exist_ok=True)
    if not (directory / ".git").exists():
        git(directory, "init", "-q")
        git(directory, "config", "core.autocrlf", "false")
        git(directory, "remote", "add", "origin", BRAVE_URL)
    git(directory, "fetch", "-q", "--depth", "1", "origin", f"refs/tags/{tag}")
    git(directory, "checkout", "-q", "-f", "--detach", "FETCH_HEAD")
    git(directory, "clean", "-qfd")


def download(url, target):
    """Writes the upstream file; a file the pinned source lacks stays absent."""
    for attempt in range(5):
        try:
            with urllib.request.urlopen(url, timeout=60) as response:
                content = response.read()
            break
        except urllib.error.HTTPError as error:
            if error.code == 404:
                return
            failure = error
        except OSError as error:
            failure = error
        time.sleep(2 ** attempt)
    else:
        sys.exit(f"{url}: {failure}")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(content)


def materialize(directory, repository, ref, paths):
    """The touched files alone, in an empty repository `git apply` works in."""
    directory.mkdir(parents=True, exist_ok=True)
    if not (directory / ".git").exists():
        git(directory, "init", "-q")
    for path in paths:
        (directory / path).unlink(missing_ok=True)
    base = f"https://raw.githubusercontent.com/{repository}/{ref}/"
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        list(pool.map(lambda path: download(base + urllib.parse.quote(path), directory / path),
                      sorted(paths)))


def apply(directory, patch, label, failures):
    result = git(directory, "apply", "--whitespace=nowarn", str(patch.resolve()), check=False)
    if result.returncode:
        failures.append(f"{label}: {patch.name}\n{result.stderr.strip()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True, help="empty or reusable directory")
    arguments = parser.parse_args()

    repository = arguments.repository.resolve()
    config = repository / "browser/config"
    integration = repository / "browser/integration/brave"
    pin = lambda name: (config / name).read_text(encoding="utf-8").strip()
    work = arguments.work.resolve()
    brave, chromium, v8 = work / "brave", work / "src", work / "v8"

    clone_brave(brave, pin("brave-core.rev"))

    stacks = {
        "brave": sorted((integration / "patches").glob("*.patch")),
        "chromium": sorted((integration / "patches/chromium").glob("*.patch")),
        "v8": sorted((integration / "patches/v8").glob("*.patch")),
    }
    upstream = {
        "chromium": sorted((brave / "patches").glob("*.patch")),
        "v8": sorted((brave / "patches/v8").glob("*.patch")),
    }
    failures = []
    for name, directory, source, ref in (
            ("chromium", chromium, "chromium/chromium", "refs/tags/" + pin("chromium.rev")),
            ("v8", v8, "v8/v8", pin("v8.rev"))):
        ours = set().union(*(targets(patch) for patch in stacks[name]))
        materialize(directory, source, ref, ours)
        for patch in upstream[name]:
            if targets(patch) & ours:
                apply(directory, patch, f"Brave's {name} patch", failures)

    # The overlay must only add files to brave-core.
    overlay = integration / "overlay"
    for source in sorted(path for path in overlay.rglob("*") if path.is_file()):
        relative = source.relative_to(overlay)
        if (brave / relative).exists():
            failures.append(f"overlay replaces an upstream file: {relative}")
        (brave / relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, brave / relative)

    for name, directory in (("brave", brave), ("chromium", chromium), ("v8", v8)):
        for patch in stacks[name]:
            apply(directory, patch, f"{name} patch", failures)
        print(f"{name}: {len(stacks[name])} patches checked")

    if failures:
        print("\n\n".join(failures), file=sys.stderr)
        return 1
    print("The overlay and every patch apply to the pinned sources.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
