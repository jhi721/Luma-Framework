"""Views of Amazon Lumberyard Bistro (https://developer.nvidia.com/orca/amazon-lumberyard-bistro, CC-BY 4.0) for Check.py: still ones and walks.

The folder (LUMA_BISTRO, S:/tmp/bistro without it) has the archive's Bistro_v5_2 and ufbx.c and ufbx.h (https://github.com/ufbx/ufbx). What MeshTrace.cpp
makes of them is kept there."""
import hashlib
import os
import struct
import subprocess
import threading

import numpy as np

import Scenes

F32 = np.float32
FOLDER = os.environ.get("LUMA_BISTRO", "S:/tmp/bistro")
HERE = os.path.dirname(os.path.abspath(__file__))
# Model, position, yaw and pitch in degrees
VIEWS = {
    "street": ("BistroExterior", (14.6, 3, -41.8), -153, -8),  # Poles, hedges and ivy
    "facade": ("BistroExterior", (-10, 3, 5), -90, -8),  # Window bars, a lamp and posts
    "cafe": ("BistroInterior", (0.05, 1.6, -1.43), 90, -10),  # Chairs, shelves and bottles
    "table": ("BistroInterior", (3, 1.6, -1), 60, -15),  # Glasses, plates and cutlery up close
}
THIN = ("street", "facade")
# Forward and to the side a frame in meters, and the turn in degrees
WALKS = {"street": (0.03, 0.008, 0.15), "cafe": (0.015, 0.005, 0.25)}
TRUTH_RAYS = 256
lock = threading.Lock()


class Frame(Scenes.Frame):
    def __init__(self, model, camera, previous, index, key):
        super().__init__([], camera, previous, index, key)
        self.model, self.path, self.rays = model, None, 0

    def load(self):
        """Depth, normals and whether anything is there"""
        with np.load(self.path) as file:
            return file["depth"], file["normals"].astype(F32) / 127, np.where(file["depth"] < 999, F32(1), F32(-1))

    def load_truth(self):
        with np.load(self.path) as file:
            return file["truth"].astype(F32) / 65535


def get_program():
    path = os.path.join(FOLDER, "MeshTrace.exe")
    source = os.path.join(HERE, "MeshTrace.cpp")
    if not os.path.exists(path) or os.path.getmtime(path) < os.path.getmtime(source):
        vswhere = os.path.join(os.environ["ProgramFiles(x86)"], "Microsoft Visual Studio", "Installer", "vswhere.exe")
        studio = subprocess.run([vswhere, "-latest", "-products", "*", "-property", "installationPath"], capture_output=True, text=True, check=True).stdout.strip()
        script = os.path.join(FOLDER, "build.cmd")
        with open(script, "w") as file:
            file.write(f'@call "{studio}\\VC\\Auxiliary\\Build\\vcvarsall.bat" x64 >nul 2>&1\n@cl /nologo /O2 /MD /c ufbx.c && cl /nologo /std:c++latest /EHsc /O2 /fp:fast /arch:AVX2 /MD /W4 /external:I . /external:W0 "{source}" ufbx.obj /Fe:MeshTrace.exe\n')
        built = subprocess.run(["cmd", "/c", script], capture_output=True, text=True, cwd=FOLDER)
        assert built.returncode == 0, built.stdout
    return path


def make_alpha():
    """The textures with holes, as MeshTrace reads them"""
    folder = os.path.join(FOLDER, "alpha")
    if not os.path.isdir(folder):
        from PIL import Image
        textures = os.path.join(FOLDER, "Bistro_v5_2", "Textures")
        os.mkdir(folder)
        for name in os.listdir(textures):
            if name.endswith("BaseColor.dds"):
                image = Image.open(os.path.join(textures, name))
                if "A" in image.getbands():
                    image.thumbnail((1024, 1024), Image.NEAREST)
                    alpha = np.asarray(image.getchannel("A"))
                    if (alpha < 128).mean() > 0.01:
                        with open(os.path.join(folder, name[:-4] + ".alpha"), "wb") as file:
                            file.write(struct.pack("II", *alpha.shape[::-1]) + alpha.tobytes())
    return folder


def prepare(frames, *shape):
    with lock:
        return make_missing(frames, *shape)


def make_missing(frames, radius=0.5 * 1.457, falloff=0.615):
    """Makes the images of the frames that aren't there yet"""
    folder = os.path.join(FOLDER, "frames")
    os.makedirs(folder, exist_ok=True)
    missing = {}
    for frame in frames:
        camera = frame.camera
        numbers = " ".join(f"{value:.9g}" for value in (*camera.origin, *camera.axes.ravel(), *camera.mul, *camera.add)) + f" {camera.size[0]} {camera.size[1]} {frame.rays} {radius:.9g} {falloff}"
        frame.path = os.path.join(folder, hashlib.sha1(f"{frame.model} {numbers}".encode()).hexdigest()[:20] + ".npz")
        if not os.path.exists(frame.path):
            missing.setdefault(frame.model, {})[frame.path] = numbers, frame
    for model, jobs in missing.items():
        job = os.path.join(folder, f"job{os.getpid()}")
        with open(job, "w") as file:
            file.writelines(f"camera {numbers} {path}.{os.getpid()}.raw\n" for path, (numbers, _) in jobs.items())
        ran = subprocess.run([get_program(), os.path.join(FOLDER, "Bistro_v5_2", model + ".fbx"), make_alpha(), job], capture_output=True, text=True)
        assert ran.returncode == 0, ran.stdout
        for path, (_, frame) in jobs.items():
            raw, part = f"{path}.{os.getpid()}.raw", f"{path}.{os.getpid()}.npz"
            texels = np.fromfile(raw, F32).reshape(frame.camera.size[1], frame.camera.size[0], -1)
            truth = {"truth": np.rint(texels[..., 4] * 65535).astype(np.uint16)} if frame.rays else {}
            np.savez(part, depth=texels[..., 0], normals=np.rint(np.dstack([texels[..., 1:4], np.zeros(texels.shape[:2])]) * 127).astype(np.int8), **truth)
            os.replace(part, path)
            os.remove(raw)
        os.remove(job)
    return frames


def make_camera(name, size, jitter=(0, 0), frame=0):
    _, origin, yaw, pitch = VIEWS[name]
    forward, side, turn = WALKS.get(name, (0, 0, 0))
    angle = np.radians(yaw)
    moved = np.array(origin, float) + frame * (forward * np.array([np.sin(angle), 0, -np.cos(angle)]) + side * np.array([np.cos(angle), 0, np.sin(angle)]))
    return Scenes.Camera(size, moved, np.radians(yaw + turn * frame), np.radians(pitch), jitter)


def make_still(name, size, count, jitters=True):
    cameras = [make_camera(name, size, Scenes.get_jitter(i) if jitters else (0, 0)) for i in range(count)]
    frames = [Frame(VIEWS[name][0], cameras[i], cameras[max(i - 1, 0)], i, i % Scenes.JITTERS if jitters else -1) for i in range(count)]
    if not jitters:
        frames[0].rays = TRUTH_RAYS
    return prepare(frames)


def make_walk(name, size, count):
    cameras = [make_camera(name, size, Scenes.get_jitter(i), i) for i in range(count)]
    return prepare([Frame(VIEWS[name][0], cameras[i], cameras[max(i - 1, 0)], i, i) for i in range(count)])
