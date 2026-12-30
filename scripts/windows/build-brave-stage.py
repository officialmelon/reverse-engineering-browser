#!/usr/bin/env python3
"""Lets one Brave build cross several CI jobs.

  run --deadline EPOCH -- COMMAND...  stop the command at the deadline (exit 124)
  save ROOT ARCHIVE                   archive a tree, keeping times and links
  restore ARCHIVE ROOT                restore it to the same path
  overlay SOURCE CHECKOUT             write the overlay files whose bytes differ
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

TIMED_OUT = 124
LINKS = "reb-links.json"


def run(deadline, command):
    """Ctrl+Break lets siso drop the outputs of the actions it interrupts."""
    seconds = deadline - time.time()
    if seconds < 60:
        return TIMED_OUT
    process = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                               creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
    try:
        return process.wait(seconds)
    except subprocess.TimeoutExpired:
        print("Time limit reached; stopping the build.", flush=True)
        process.send_signal(signal.CTRL_BREAK_EVENT)
        try:
            process.wait(180)
        except subprocess.TimeoutExpired:
            pass
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], check=False,
                       capture_output=True)
        # Siso and the compilers can outlive the process that started them.
        # Killing by name would also hit unrelated builds, so only on a runner
        # that holds nothing but this job.
        if os.environ.get("GITHUB_ACTIONS") == "true":
            for name in ("siso.exe", "ninja.exe", "clang-cl.exe", "lld-link.exe", "rustc.exe"):
                subprocess.run(["taskkill", "/F", "/T", "/IM", name], check=False,
                               capture_output=True)
        return TIMED_OUT


def is_junction(path):
    try:
        return bool(os.lstat(path).st_reparse_tag == 0xA0000003)
    except (OSError, AttributeError):
        return False


def take_links(root):
    """Removes every junction and symlink, which 7-Zip would follow or lose."""
    links = []
    for directory, directories, files in os.walk(root):
        for name in list(directories) + files:
            path = os.path.join(directory, name)
            junction = is_junction(path)
            if not junction and not os.path.islink(path):
                continue
            target = os.readlink(path)
            if target.startswith("\\\\?\\"):
                target = target[4:]
            is_directory = junction or os.path.isdir(path)
            links.append({"path": os.path.relpath(path, root), "target": target,
                          "junction": junction, "directory": is_directory})
            if junction or (is_directory and name in directories):
                os.rmdir(path)
            else:
                os.remove(path)
            if name in directories:
                directories.remove(name)
    return links


def make_links(root, links):
    for link in links:
        path = os.path.join(root, link["path"])
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if link["junction"]:
            subprocess.run(["cmd", "/c", "mklink", "/J", path, link["target"]], check=True,
                           capture_output=True)
        else:
            os.symlink(link["target"], path, target_is_directory=link["directory"])


def seven_zip():
    found = shutil.which("7z") or r"C:\Program Files\7-Zip\7z.exe"
    if not os.path.isfile(found):
        sys.exit("7-Zip is required")
    return found


def save(root, archive):
    root = Path(root).resolve()
    links = take_links(str(root))
    (root / LINKS).write_text(json.dumps(links), encoding="utf-8")
    Path(archive).parent.mkdir(parents=True, exist_ok=True)
    # Relative names: the archive holds the tree's content, not its path.
    subprocess.run([seven_zip(), "a", "-t7z", "-mx=1", "-mmt=on", "-mtc=on", "-bsp0", "-bso0",
                    str(Path(archive).resolve()), "."], cwd=root, check=True)
    print(f"Saved {root} ({len(links)} links) to {archive}: "
          f"{os.path.getsize(archive) / 2**30:.1f} GiB")


def restore(archive, root):
    Path(root).mkdir(parents=True, exist_ok=True)
    subprocess.run([seven_zip(), "x", "-y", "-bsp0", "-bso0", f"-o{root}", str(archive)],
                   check=True)
    manifest = Path(root) / LINKS
    make_links(str(Path(root).resolve()), json.loads(manifest.read_text(encoding="utf-8")))
    manifest.unlink()


def overlay(source, checkout):
    """An unchanged file keeps its timestamp, so it is not built again."""
    written = 0
    for path in sorted(Path(source).rglob("*")):
        if not path.is_file():
            continue
        target = Path(checkout) / path.relative_to(source)
        content = path.read_bytes()
        if b"\0" not in content:
            content = content.replace(b"\r\n", b"\n")
        if not target.is_file() or target.read_bytes() != content:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
            written += 1
    print(f"Overlay: wrote {written} files")


def main(arguments):
    if len(arguments) >= 4 and arguments[0] == "run" and arguments[1] == "--deadline":
        command = arguments[3:]
        if command[0] == "--":
            command = command[1:]
        return run(float(arguments[2]), command)
    operations = {"save": save, "restore": restore, "overlay": overlay}
    if len(arguments) == 3 and arguments[0] in operations:
        operations[arguments[0]](arguments[1], arguments[2])
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
