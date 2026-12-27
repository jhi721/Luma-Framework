"""What both runners (Runs.py, Runner.py) and the check scripts use: the folders of runs, the display's HDR, and the report at the end"""
import ctypes
import functools
import glob
import hashlib
import os
import re
import shutil
import struct
import sys

import DriverErrors

LUMA2 = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
REPLACEMENTS = os.path.join(LUMA2, "Resources", "DOOM 2016", "Shaders")
SKIPPED = "skipped: "
DUMP_PREFIX = "Hang-"  # Of an app that had to be ended (Harness.py)


@functools.cache  # Several runs have the same libraries, which no run changes
def get_digest(file):
    with open(file, "rb") as source:
        return hashlib.sha1(source.read())


def make_run_folder(name, files, options=""):
    """A folder for an app that creates one kind of device: `name` and a digest of what decides the device's extensions and features, `files` (the app, Luma's
    dll, DXVK's), which are copied there, and `options`. The same builds run from the same folder again.

    AMD's driver (32.0.21045.35002) has a shader cache per exe path, and gives a device the entries made with other extensions: the shaders then write nothing,
    without an error. So no path may ever create two kinds of devices."""
    digest = hashlib.sha1(options.encode())
    for file in files:
        digest.update(get_digest(file).digest())
    folder = f"{name}-{digest.hexdigest()[:8]}"
    os.makedirs(os.path.join(folder, "Luma"), exist_ok=True)
    # Of other builds: Luma's compiled shaders are still good, their keys have everything they depend on. The dumps are for who looks into a hang.
    for old in glob.glob(glob.escape(name) + "-" + "[0-9a-f]" * 8):
        # Only what this function made
        if old == folder or os.path.islink(old) or os.path.isjunction(old) or not os.path.isdir(os.path.join(old, "Luma")):
            continue
        cache = os.path.join("Luma", "Shaders", "Cache")
        if os.path.isdir(os.path.join(old, cache)) and not os.path.isdir(os.path.join(folder, cache)):
            shutil.copytree(os.path.join(old, cache), os.path.join(folder, cache))
        for dump in glob.glob(os.path.join(glob.escape(old), DUMP_PREFIX + "*.dmp")):
            shutil.copy2(dump, folder)
        shutil.rmtree(old, ignore_errors=True)
    for file in files:
        shutil.copyfile(file, os.path.join(folder, os.path.basename(file)))
    return folder


def copy_changes(source, target, kept=()):
    """Makes the folder `target` the same as `source`, but for the entries `kept`. A file with the source's size and time is the last run's copy, as both have the time of the original."""
    os.makedirs(target, exist_ok=True)
    wanted = {entry.name: entry for entry in os.scandir(source)}
    there = {}
    for entry in os.scandir(target):
        if entry.name in kept:
            continue
        if entry.name in wanted and entry.is_dir() == wanted[entry.name].is_dir():
            there[entry.name] = entry.stat()
        elif entry.is_dir():
            shutil.rmtree(entry.path)
        else:
            os.remove(entry.path)
    for name, entry in wanted.items():
        path = os.path.join(target, name)
        if entry.is_dir():
            copy_changes(entry.path, path)
        elif name not in there or (there[name].st_size, there[name].st_mtime_ns) != (entry.stat().st_size, entry.stat().st_mtime_ns):
            shutil.copy2(entry.path, path)


def copy_resources(name, folder):
    """Global's Shaders or Textures next to a run's Luma, as in a released mod. Without the last run's, which the repository may not have anymore. The compiled shaders stay."""
    copy_changes(os.path.join(LUMA2, "Resources", "Global", name), os.path.join(folder, "Luma", name), ["Cache"])


def lacks_changes(build, other):
    """Whether the build isn't there, or is from before a change that `other` has: then a run with it would pass on the old code. Only being the older one is fine, another
    build would change nothing."""
    if not os.path.exists(build):
        return True
    time = os.path.getmtime(build)
    if time >= os.path.getmtime(other):
        return False
    source = os.path.join(LUMA2, "Source")
    folders = [os.path.join(source, *path) for path in (("Core",), ("Games", "DOOM 2016"))]
    files = [os.path.join(path, file) for folder in folders for path, _, names in os.walk(folder) for file in names if file.endswith((".cpp", ".hpp", ".h"))]
    return any(os.path.getmtime(file) > time for file in files + [os.path.join(source, "Tools", test, "Main.cpp") for test in ("VulkanDrawTest", "VulkanSrTest")])


def is_hdr_on():
    """Whether Windows has HDR on for every active display that supports it. Else Luma would turn it on for an HDR output, and leave it on."""
    user32 = ctypes.windll.user32
    active_paths, path_size, mode_size = 2, 72, 64
    path_count, mode_count = ctypes.c_uint32(), ctypes.c_uint32()
    if user32.GetDisplayConfigBufferSizes(active_paths, ctypes.byref(path_count), ctypes.byref(mode_count)):
        return False
    paths, modes = ctypes.create_string_buffer(path_size * path_count.value), ctypes.create_string_buffer(mode_size * mode_count.value)
    if user32.QueryDisplayConfig(active_paths, ctypes.byref(path_count), paths, ctypes.byref(mode_count), modes, None):
        return False
    states = []
    for i in range(path_count.value):
        target = paths.raw[path_size * i + 20:path_size * i + 32]  # The adapter's LUID and the target's id
        info = ctypes.create_string_buffer(struct.pack("<II", 15, 36) + target, 36)  # DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2, from Windows 11 24H2 on
        if user32.DisplayConfigGetDeviceInfo(info) == 0:
            value, _, _, mode = struct.unpack("<4I", info.raw[20:])
            is_supported, is_on = bool(value & 0x10), mode == 2
        else:
            info = ctypes.create_string_buffer(struct.pack("<II", 9, 32) + target, 32)  # DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO
            if user32.DisplayConfigGetDeviceInfo(info):
                return False
            value = struct.unpack("<I", info.raw[20:24])[0]
            is_supported, is_on = bool(value & 1), bool(value & 2)
        if is_supported or is_on:
            states.append(is_on)
    return bool(states) and all(states)


def remove_replacements():
    """Those that checks which were ended left in the repository's folder. Only while none runs: they all write there."""
    for path in glob.glob(os.path.join(glob.escape(REPLACEMENTS), "CaptureTest_*.hlsl")):
        os.remove(path)


def report(results, since, skipped=()):
    """Prints what each run said ({run: (whether it failed, its output)}), what the display drivers logged since `since`, and the last line, which names what was skipped.
    Returns how many failed."""
    sys.stdout.reconfigure(errors="replace")
    for run, (_, text) in results.items():
        print(f"{run}:\n{text}")
    errors, text = DriverErrors.read_last(since)
    print(f"display drivers:\n{text}")
    skipped = [*skipped, *(f"{run}, {what}" for run, (_, text) in results.items() for what in re.findall(rf"^ *{SKIPPED}(.*)", text, re.MULTILINE))]
    failed = sum(bool(failed) for failed, _ in results.values()) + errors
    print((f"{failed} failed" if failed else "All passed") + (f", {SKIPPED}" + "; ".join(skipped) if skipped else ""))
    return failed
