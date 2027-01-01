"""What the tests' runners build with: stamps of what an output is made from, and programs of C++ sources, of which only what changed is compiled again.

A stamp is of contents, as times would keep another checkout's output, or one made with other options. The objects are in %TEMP%\\LumaTestObjects under their stamps, for all the
checkouts: going from one to another and back compiles nothing. Those that nothing used for a few days are removed.
The folders of the tests are the checkout's own, GBs of them: those of a checkout that is gone are removed when a test of another one runs.
"""
import dataclasses
import functools
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

LUMA2 = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
CORE = os.path.join(LUMA2, "Source", "Core")
EXTERNAL = os.path.join(os.path.dirname(LUMA2), "Source", "External")
SHARED = os.path.join(os.path.dirname(LUMA2), "Source", "Shared")
SHADERS = os.path.join(LUMA2, "Resources", "Global", "Shaders")
INCLUDED_FROM = (CORE, SHADERS, SHARED)  # After the file's own folder and those of the options. Windows' and the compiler's headers aren't found there: its version stands for them.
OBJECTS = os.path.join(tempfile.gettempdir(), "LumaTestObjects")
CHECKOUT = os.path.basename(os.path.dirname(LUMA2))
MARK = "Checkout.txt"  # In a test's folder: the path of its checkout. The Run.cmd of VulkanCaptureTest and VulkanDlssTest write it too.
REMOVED = ".removed"
KEPT_SECONDS = 3 * 24 * 3600
DEFINES = ("/DUNICODE", "/D_UNICODE", "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN")
OPTIONS = ("/std:c++latest", "/EHsc", "/MD", "/W4", *DEFINES)



def get_out(name):
    """Where a test is built and run. Of this checkout alone: another one's runner would leave its own build there."""
    if out := os.environ.get("OUT"):
        return out
    remove_orphans(tempfile.gettempdir())
    out = os.path.join(tempfile.gettempdir(), f"{name}_{CHECKOUT}")
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, MARK), "w", encoding="utf-8") as file:
        file.write(os.path.dirname(LUMA2))
    return out


def is_orphan(folder):
    """Whether its checkout is gone. Not without a mark, or while the checkout's drive is away."""
    try:
        with open(os.path.join(folder, MARK), encoding="utf-8") as file:
            checkout = file.read().strip()
    except (OSError, UnicodeDecodeError):
        return False
    drive = os.path.splitdrive(checkout)[0]
    return bool(drive) and os.path.isdir(drive + os.sep) and not os.path.isdir(os.path.join(checkout, "Luma2", "Source"))


def remove_orphans(parent):
    for entry in os.scandir(parent):
        if not entry.name.startswith("Luma") or not entry.is_dir(follow_symlinks=False) or entry.is_junction():
            continue
        path = entry.path
        if not path.endswith(REMOVED):
            if not is_orphan(path):
                continue
            try:
                # Fails while something runs in it, and only one runner gets to do it
                os.rename(path, path + REMOVED)
            except OSError:
                continue
            path += REMOVED
        shutil.rmtree(path, ignore_errors=True)  # What is left goes the next time


@functools.cache
def read_source(path):
    """The digest of a file, and what it includes"""
    with open(path, "rb") as file:
        text = file.read()
    return hashlib.sha1(text).digest(), [name.decode() for name in re.findall(rb'^\s*#\s*include\s*["<]([^">]+)[">]', text, re.MULTILINE)]


def add_included(path, found, read, folders):
    """The file and what it includes of Luma's, the tests' and the vendored ones, by path"""
    path = os.path.normpath(path)
    if path in found:
        return
    found[path], names = read(path)
    for name in names:
        for folder in (os.path.dirname(path), *folders, *INCLUDED_FROM):
            included = os.path.join(folder, name)
            if os.path.isfile(included):
                add_included(included, found, read, folders)
                break


def get_stamp(command, *sources, read=read_source, folders=()):
    """Of all that decides an output. `folders`: of the includes, in the command"""
    found = {}
    for source in sources:
        add_included(source, found, read, folders)
    digest = hashlib.sha1(str(command).encode())
    for path in sorted(found):
        digest.update(found[path])
    return digest.hexdigest()


def get_mark(output, stamp):
    """With the output's own time and size: one that something else put there isn't the one of the stamp"""
    state = os.stat(output)
    return f"{stamp} {state.st_size} {state.st_mtime_ns}"


def is_current(output, stamp):
    try:
        with open(output + ".stamp") as file:
            return file.read() == get_mark(output, stamp)
    except FileNotFoundError:
        return False


def forget(output):
    """While it's made: a half of it isn't the last one"""
    if os.path.exists(output + ".stamp"):
        os.remove(output + ".stamp")


def set_current(output, stamp):
    with open(output + ".stamp", "w") as file:
        file.write(get_mark(output, stamp))


def run(command, **options):
    result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", **options)
    if result.returncode:
        sys.exit(f"{command}\n{result.stdout}")
    return result.stdout


def compile_shader(command, source, output):
    """`command` without its output's option: dxc's or glslang's"""
    command = [*command, "-o" if "glslang" in command[0] else "-Fo", output, source]
    stamp = get_stamp(command, source)
    if not is_current(output, stamp):
        forget(output)
        run(command)
        set_current(output, stamp)


@functools.cache
def get_studio():
    """Visual Studio's folder, and the versions of its compiler and of Windows' SDKs"""
    vswhere = os.path.join(os.environ["ProgramFiles(x86)"], "Microsoft Visual Studio", "Installer", "vswhere.exe")
    studio = run([vswhere, "-latest", "-products", "*", "-property", "installationPath"]).strip()
    with open(os.path.join(studio, "VC", "Auxiliary", "Build", "Microsoft.VCToolsVersion.default.txt")) as file:
        compiler = file.read().strip()
    return studio, compiler + "".join(sorted(os.path.basename(path) for path in glob.glob(os.path.join(os.environ["ProgramFiles(x86)"], "Windows Kits", "10", "Include", "*"))))


environments, environments_lock = {}, threading.Lock()


def get_environment(platform):
    """The compiler's: x64 or x86"""
    studio, _ = get_studio()
    with environments_lock:
        if platform not in environments:
            script = os.path.join(studio, "VC", "Auxiliary", "Build", "vcvarsall.bat")
            text = run(f'cmd /d /s /c ""{script}" {platform} >nul 2>&1 && set"')
            environments[platform] = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
        return environments[platform]


def run_tool(platform, command, folder):
    environment = get_environment(platform)
    path = next(value for name, value in environment.items() if name.upper() == "PATH")
    return run([shutil.which(command[0], path=path), *command[1:]], env=environment, cwd=folder)


@dataclasses.dataclass(frozen=True)
class Program:
    """An exe or, with /LD, a dll"""
    name: str
    sources: tuple  # Paths, or patterns of them. A .rc is one too.
    options: tuple = ()  # Of the compiler, beside OPTIONS
    libraries: tuple = ()  # And the linker's options. One made by a program before this one: its name.


def make_object(platform, source, options):
    """The object of a source, compiled if nothing made the same one before"""
    is_resource = source.endswith(".rc")
    command = ["rc", "/nologo"] if is_resource else ["cl", "/nologo", "/c", *OPTIONS, *options]
    forced = [os.path.join(CORE, option[3:]) for option in options if option.startswith("/FI")]
    inputs = (get_studio()[1], platform, command, source), source, *forced
    folders = [option if name in ("/I", "/external:I") else option.removeprefix("/external:I").removeprefix("/I") for name, option in zip((None, *options), options)
               if name in ("/I", "/external:I") or (option.startswith(("/I", "/external:I")) and option not in ("/I", "/external:I"))]
    stamp = get_stamp(*inputs, folders=folders)
    made = os.path.join(OBJECTS, stamp + (".res" if is_resource else ".obj"))
    if os.path.exists(made):
        os.utime(made)
        return made
    # Another runner can make the same one meanwhile
    part = f"{made[:-4]}.{os.getpid()}{made[-4:]}"
    run_tool(platform, [*command, "/fo" if is_resource else "/Fo" + part, *([part] if is_resource else []), source], OBJECTS)
    if get_stamp(*inputs, read=read_source.__wrapped__, folders=folders) != stamp:
        os.remove(part)
        sys.exit(f"{source}, or what it includes, changed while it was compiled: run it again")
    os.replace(part, made)
    return made


def remove_unused():
    for entry in os.scandir(OBJECTS):
        if time.time() - entry.stat().st_mtime > KEPT_SECONDS:
            try:
                os.remove(entry.path)
            except OSError:  # Another runner did, or uses it
                pass


def build_programs(programs, folders, variants):
    """Makes the programs of each variant in its folder. `folders` and `variants` are by its name: a path, and ("x64" or "x86", more options).
    All are compiled at once, a failure ends the script."""
    os.makedirs(OBJECTS, exist_ok=True)
    remove_unused()
    sources = {program: [path for source in program.sources for path in (sorted(glob.glob(source)) if "*" in source else [source])] for program in programs}

    def link(variant):
        folder, (platform, _) = folders[variant], variants[variant]
        for program in programs:
            made = objects[variant, program]
            command = ["cl", "/nologo", "/MD", *(option for option in program.options if option == "/LD"), *made, "/Fe:" + program.name, *(["/link", *program.libraries] if program.libraries else [])]
            # The import libraries of the ones before it
            own = [is_made.get((variant, os.path.splitext(library)[0])) for library in program.libraries]
            output, stamp = os.path.join(folder, program.name), get_stamp((get_studio()[1], command, own))
            is_made[variant, os.path.splitext(program.name)[0]] = stamp
            if not is_current(output, stamp):
                forget(output)
                run_tool(platform, command, folder)
                set_current(output, stamp)

    is_made = {}
    for folder in folders.values():
        os.makedirs(folder, exist_ok=True)
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        # Once for the programs that share a source
        make = functools.cache(lambda *arguments: pool.submit(make_object, *arguments))
        jobs = {(variant, program): [make(platform, source, (*program.options, *options)) for source in sources[program]]
                for variant, (platform, options) in variants.items() for program in programs}
        objects = {key: [job.result() for job in made] for key, made in jobs.items()}
        list(pool.map(link, variants))
