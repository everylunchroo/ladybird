"""Deletes what older builds left in the cargo folders of Build/release. Fork/env.cmd runs it after each build that passed.

cargo names its outputs after a hash of all that a crate is built from, and never deletes those of an older hash, so
each new dependency or toolchain adds a whole generation of libraries. The commands of the build, run again, build
nothing and name every file they use. What has a hash that none of them names is from an older build.

Usage: Fork\\env.cmd py Fork\\prune-build.py [--dry-run] [--force]
Check: py Fork\\prune-build.py --self-test
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

BUILD_DIR = Path(__file__).resolve().parent.parent / "Build" / "release"
TEST_FOLDER_DAYS = 3
# A hash is a whole part of a name (libfoo-0123456789abcdef.rlib), or a folder of its own from cargo 1.99 on.
HASH = re.compile(r"(?:^|[-\\/])([0-9a-f]{16})(?=[-.\\/]|$)")
CARGO_COMMAND = re.compile(r'"(?P<cd>cd /D \S+) && .*?run_quiet\.cmake -- (?P<run>.*? rustc )(?P<arguments>.*?) && ')


class PruneError(Exception):
    pass


def ninja(build_dir, *arguments):
    command = ["ninja", "-C", str(build_dir), *arguments]
    return subprocess.run(command, capture_output=True, text=True, check=True).stdout


def cargo_commands(build_dir):
    """The cargo commands of the build, by the target folder that each builds in."""
    # After a build of one target, the commands of the other crates would build them here.
    if "Building Rust " in ninja(build_dir, "-n"):
        raise PruneError("some crates are not built yet")
    listing = ninja(build_dir, "-t", "commands")
    commands = {}
    for line in listing.splitlines():
        if "run_quiet.cmake" not in line or "cargo.exe rustc " not in line:
            continue
        match = CARGO_COMMAND.search(line)
        target_dir = re.search(r"--target-dir (\S+)", line)
        if not match or not target_dir:
            raise PruneError(f"cannot read the cargo command {line[:200]}")
        command = f"{match['cd']} && {match['run']}--message-format=json {match['arguments']}"
        commands.setdefault(Path(target_dir[1]), []).append(command)
    if not commands:
        raise PruneError("the build has no cargo commands")
    return commands


def cargo_messages(command):
    result = subprocess.run(f'cmd.exe /C "{command}"', capture_output=True, text=True, encoding="utf-8")
    if result.returncode != 0:
        raise PruneError(f"cargo failed: {result.stderr.strip()[-500:]}")
    return [json.loads(line) for line in result.stdout.splitlines() if line.startswith("{")]


def hashes_of_links(target_dir):
    """The hash of each output by its file number. cargo hard links a library to a second name without the hash."""
    hashes = {}
    for folder in output_folders(target_dir):
        for name in ("deps", "build"):
            for parent, _, files in os.walk(folder / name):
                for file in files:
                    path = os.path.join(parent, file)
                    if match := HASH.search(os.path.relpath(path, folder)):
                        hashes[os.stat(path).st_ino] = match[1]
    return hashes


def live_outputs(messages, target_dir):
    """The hashes that the cargo messages name, and the crates of which a file has no hash at all, such as a program."""
    links = None
    hashes, unhashed_crates = set(), set()
    for message in messages:
        if message["reason"] == "build-script-executed":
            files = [message["out_dir"]]
        elif message["reason"] == "compiler-artifact":
            if not message["fresh"]:
                raise PruneError(f"{message['target']['name']} was not up to date")
            files = message["filenames"]
        else:
            continue
        for file in files:
            match = HASH.search(os.path.relpath(file, target_dir))
            if match:
                hashes.add(match[1])
                continue
            if links is None:
                links = hashes_of_links(target_dir)
            if hash := links.get(os.stat(file).st_ino):
                hashes.add(hash)
            elif message["target"]["kind"] == ["bin"]:
                unhashed_crates.add(Path(message["manifest_path"]).parent.name)
                unhashed_crates.add(message["target"]["name"])
            else:
                raise PruneError(f"cannot tell which build {file} is from")
    if not hashes:
        raise PruneError(f"cargo named no output in {target_dir}")
    return hashes, unhashed_crates


def output_folders(target_dir):
    """The folders with the outputs for the host and for the target: release and <triple>/release."""
    return [p.parent for pattern in ("*/.fingerprint", "*/*/.fingerprint") for p in target_dir.glob(pattern)]


def dead_outputs(target_dir, live, unhashed_crates):
    for folder in output_folders(target_dir):
        for pattern in ("deps/*", ".fingerprint/*", "build/*", "build/*/*"):
            for path in folder.glob(pattern):
                match = HASH.search(path.name)
                # NB: The files in a build script's own folder go with that folder, by its name.
                if not match or match[1] in live or (pattern == "build/*/*" and path.name != match[1]):
                    continue
                if path.name[: match.start()] not in unhashed_crates:
                    yield path


def host_debug_info(target_dir, dead):
    """The .pdb files of build scripts and proc macros. Nothing reads them, and cargo does not miss them."""
    for pattern in ("release/deps/*.pdb", "release/build/*/*.pdb"):
        yield from (path for path in target_dir.glob(pattern) if path not in dead and path.parent not in dead)


def size_of(path):
    """What deleting the path frees: a file with a second name outside of it still takes its space."""
    files = [path] if path.is_file() else [p for p in path.rglob("*") if p.is_file()]
    return sum(s.st_size / s.st_nlink for s in (f.stat() for f in files))


def delete(paths, dry_run):
    freed = sum(size_of(path) for path in paths)
    for path in [] if dry_run else paths:
        if path.is_dir():
            shutil.rmtree(path)
        else:
            path.unlink()
    return freed


def prune_target_dir(target_dir, commands, dry_run):
    messages = (message for command in commands for message in cargo_messages(command))
    live, unhashed_crates = live_outputs(messages, target_dir)
    dead = set(dead_outputs(target_dir, live, unhashed_crates))
    return delete([*dead, *host_debug_info(target_dir, dead)], dry_run)


def old_test_folders(cargo_dir):
    """Fork/rust-test.cmd builds the tests of each crate in a folder of their own, which the build never uses."""
    limit = time.time() - TEST_FOLDER_DAYS * 24 * 60 * 60
    for folder in cargo_dir.glob("tests/*"):
        if max((p.stat().st_mtime for p in folder.rglob("*")), default=0) < limit:
            yield folder


def prune(build_dir, dry_run, force):
    cargo_dir = build_dir / "cargo"
    stamp = cargo_dir / "prune.stamp"
    freed = delete(list(old_test_folders(cargo_dir)), dry_run)
    # Each cargo command of the build writes a log, so without a newer one no cargo ran.
    logs = [log.stat().st_mtime for pattern in ("*/*/*", "*/*/*/*") for log in cargo_dir.glob(f"{pattern}/cargo-*.log")]
    if force or not stamp.exists() or max(logs, default=0) > stamp.stat().st_mtime:
        started = time.time()
        commands = cargo_commands(build_dir)
        # cargo locks a target folder, so only commands in different ones run side by side.
        with ThreadPoolExecutor() as pool:
            results = list(pool.map(lambda item: prune_target_dir(*item, dry_run), commands.items()))
        freed += sum(results)
        if not dry_run:
            stamp.touch()
            os.utime(stamp, (started, started))
    verb = "would free" if dry_run else "freed"
    print(f"prune-build: {verb} {freed / 2**30:.2f} GB of older builds")


def self_test():
    live, dead = "a" * 16, "b" * 16
    with tempfile.TemporaryDirectory() as temp:
        target = Path(temp)
        release = target / "triple" / "release"
        keep = [f"deps/libx-{live}.rlib", f".fingerprint/x-{live}/f", f"build/x-{live}/out/{dead}.rs", "deps/tool.exe"]
        keep += [f".fingerprint/tool-{dead}/f", f"build/y/{live}/f", "libx.rlib.d"]
        drop = [f"deps/libx-{dead}.rlib", f"deps/x-{dead}.d", f".fingerprint/x-{dead}/f", f"build/x-{dead}/out/f"]
        drop += [f"build/y/{dead}/f"]
        pdb = target / f"release/build/x-{live}/build_script_build.pdb"
        dead_pdb = target / f"release/build/x-{dead}/build_script_build.pdb"
        for path in (pdb, dead_pdb, target / "release/.fingerprint/f"):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("x")
        for name in keep + drop:
            (release / name).parent.mkdir(parents=True, exist_ok=True)
            (release / name).write_text("x")
        os.link(release / f"deps/libx-{live}.rlib", release / "libx.rlib")

        def artifact(name, kind, fresh=True):
            return {
                "reason": "compiler-artifact",
                "fresh": fresh,
                "filenames": [str(release / name)],
                "target": {"name": "tool", "kind": [kind]},
                "manifest_path": str(target / "tool" / "Cargo.toml"),
            }

        found = live_outputs([artifact("libx.rlib", "lib"), artifact("deps/tool.exe", "bin")], target)
        assert found == ({live}, {"tool"}), found
        for bad in (artifact("libx.rlib", "lib", fresh=False), artifact("libx.rlib.d", "lib")):
            try:
                live_outputs([bad], target)
            except PruneError:
                continue
            raise AssertionError(f"{bad} was accepted")

        outputs = set(dead_outputs(target, *found))
        assert dead_pdb.parent in outputs
        assert list(host_debug_info(target, outputs)) == [pdb]
        delete(list(outputs), dry_run=True)
        assert all((release / name).exists() for name in keep + drop)
        delete(list(outputs), dry_run=False)
        assert all((release / name).exists() for name in keep)
        assert not any((release / name).exists() for name in drop)
    print("prune-build self-test passed")


def main():
    parser = argparse.ArgumentParser(description="Deletes what older builds left in the cargo folders of Build/release")
    parser.add_argument("--dry-run", action="store_true", help="only print how much it would free")
    parser.add_argument("--force", action="store_true", help="also look when no cargo ran since the last time")
    parser.add_argument("--self-test", action="store_true")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    try:
        prune(BUILD_DIR, arguments.dry_run, arguments.force)
    except (PruneError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"prune-build: deleted nothing more: {error}")


if __name__ == "__main__":
    main()
