"""Scenes of boxes and spheres in meters, y up, for AoCheck.hlsl to trace: a still camera under an upscaler's jitter, movers and a moving camera"""
import numpy as np

F32 = np.float32
MAX_OBJECTS = 768
JITTERS = 8


def halton(index, base):
    value, fraction = 0.0, 1.0
    while index:
        fraction /= base
        value += fraction * (index % base)
        index //= base
    return value


def get_jitter(frame):
    """In pixels, y down: where the image is moved to"""
    index = frame % JITTERS + 1
    return halton(index, 2) - 0.5, halton(index, 3) - 0.5


def rotate(axis, angle):
    axis = np.array(axis, float) / np.linalg.norm(axis)
    return (*(axis * np.sin(angle / 2)), np.cos(angle / 2))


def box(center, half, rotation=(0, 0, 0, 1), speed=None):
    return center, half, rotation, speed, 0


def ball(center, radius, speed=None):
    return center, (radius,) * 3, (0, 0, 0, 1), speed, 1


FLOOR = box((0, -5, -20), (60, 5, 60))
WALL = box((0, 5, -13), (60, 20, 5))  # Its face is at z = -8


def turned(angle):
    return rotate((0, 1, 0), angle)


def make_fence():
    return [box((x, 0.7, -5), (0.008, 0.7, 0.008), turned(0.3)) for x in np.arange(-3.5, 3.5, 0.14)] + [box((0, y, -5), (3.5, 0.006, 0.006)) for y in (0.3, 0.8, 1.3)]


def make_grass(count=600, seed=3):
    random = np.random.default_rng(seed)
    blades = []
    for _ in range(count):
        x, z, height = random.uniform(-2.5, 2.5), random.uniform(-6.5, -2.5), random.uniform(0.08, 0.2)
        angle, lean = random.uniform(0, np.pi), random.uniform(-0.5, 0.5)
        blades.append(box((x, height * 0.95, z), (0.006, height, 0.002), rotate((np.cos(angle), 0, np.sin(angle)), lean)))
    return blades


CRATES = [box((-1.2, 0.5, -6), (0.5, 0.5, 0.5), turned(0.5)), box((-0.4, 0.3, -5.2), (0.3, 0.3, 0.3), turned(0.2)), box((-1.1, 1.25, -6), (0.25, 0.25, 0.25), turned(0.9)), box((1.8, 0.8, -7), (0.8, 0.8, 0.8), turned(0.1)),
          box((1.0, 0.1, -4), (0.4, 0.1, 0.2), turned(-0.4))]
SCENES = {
    # Deep shelves and thin legs, which want opposite thicknesses
    "furniture": [FLOOR, WALL, *(box((-1.3, 0.05 + 0.42 * i, -5.2), (0.6, 0.02, 0.3)) for i in range(4)), box((-1.92, 0.7, -5.2), (0.02, 0.7, 0.3)), box((-0.68, 0.7, -5.2), (0.02, 0.7, 0.3)), box((-1.3, 0.7, -5.52), (0.64, 0.7, 0.02)),
                  box((1.0, 0.75, -4.6), (0.6, 0.02, 0.4)), *(box((1.0 + x, 0.37, -4.6 + z), (0.015, 0.37, 0.015)) for x in (-0.55, 0.55) for z in (-0.35, 0.35))],
    "crates": [FLOOR, WALL, box((-8, 5, -10), (5, 20, 20)), *CRATES],
    "stairs": [FLOOR, WALL, *(box((0, 0.09 * i, -4 - 0.28 * i), (2, 0.09 * i, 0.14)) for i in range(1, 13))],
    "spheres": [FLOOR, WALL, ball((-1.5, 0.6, -5), 0.6), ball((0.3, 0.9, -6), 0.9), ball((1.4, 0.35, -4), 0.35), ball((2.1, 0.25, -4.4), 0.25)],
    "fence": [FLOOR, WALL, *make_fence()],
    "grass": [FLOOR, WALL, *make_grass()],
}
THIN = ("fence", "grass")
# A box that slides over the floor and in front of the wall, and a ball the other way, 0.05 m a frame: 5 to 7 pixels at 720p. Nothing is near
# them in the last frames, so what they have on themselves stays the same.
MOVERS = [FLOOR, WALL, CRATES[3], box((-2.6, 0.45, -4.5), (0.35, 0.45, 0.35), turned(0.4), speed=(0.05, 0, 0)), ball((1.5, 0.5, -6), 0.5, speed=(-0.05, 0, 0))]
WALK = [FLOOR, WALL, *CRATES, *make_fence(), *make_grass(300)]


class Camera:
    def __init__(self, size, origin=(0, 1.7, 0), yaw=0.0, pitch=-0.2, jitter=(0, 0), fov=60):
        self.origin, self.size, self.jitter = np.array(origin, float), size, jitter
        cy, sy, cp, sp = np.cos(yaw), np.sin(yaw), np.cos(pitch), np.sin(pitch)
        forward = np.array([sy * cp, sp, -cy * cp])
        right = np.array([cy, 0, sy])
        self.axes = np.stack([right, np.cross(right, forward), forward])
        y = np.tan(np.radians(fov) / 2)
        x = y * size[0] / size[1]
        self.mul = np.array([2 * x, -2 * y])
        self.add = np.array([-x, y]) - self.mul * np.array(jitter) / np.array(size)

    def to_previous(self, previous):
        """Rows, from this view space (z away from the camera) to the previous one's"""
        return np.concatenate([previous.axes @ self.axes.T, (previous.axes @ (self.origin - previous.origin))[:, None]], 1)


class Frame:
    def __init__(self, objects, camera, previous, index, key):
        """key: frames with the same one have the same images"""
        self.camera, self.previous, self.index, self.key = camera, previous, index, key
        self.objects = np.zeros((MAX_OBJECTS, 4, 4), F32)
        self.count = len(objects)
        for i, (center, half, rotation, speed, kind) in enumerate(objects):
            moved = np.array(speed or (0, 0, 0), float)
            self.objects[i] = [[*(np.array(center, float) + moved * index), kind], [*half, 0], rotation, [*moved, speed is not None]]

    def get_constants(self, ray_index=0, radius=0.5 * 1.457, falloff=0.615):
        camera, previous = self.camera, self.previous
        head = np.zeros(32 + 12, F32)
        head[0:3] = camera.origin
        head[4:16] = np.pad(camera.axes, ((0, 0), (0, 1))).ravel()
        head[16:19] = previous.origin
        head[20:32] = np.pad(previous.axes, ((0, 0), (0, 1))).ravel()
        head[32:34], head[34:36], head[36:38] = camera.mul, camera.add, 1 / camera.mul
        head[38:42] = np.array([*camera.size, self.count, ray_index], np.uint32).view(F32)
        head[42:44] = radius, falloff
        return head.tobytes() + self.objects.tobytes()


def make_still(name, size, count, jitters=True):
    cameras = [Camera(size, jitter=get_jitter(i) if jitters else (0, 0)) for i in range(count + 1)]
    return [Frame(SCENES[name], cameras[i], cameras[i - 1 if i else 0], i, i % JITTERS if jitters else 0) for i in range(count)]


def make_movers(size, count):
    cameras = [Camera(size, jitter=get_jitter(i)) for i in range(count)]
    return [Frame(MOVERS, cameras[i], cameras[max(i - 1, 0)], i, i) for i in range(count)]


def make_walk(size, count):
    """A walk forward and to the side, with a look around: about 6 pixels a frame at 720p"""
    cameras = [Camera(size, (0.015 * i - 0.6, 1.7, 0.6 - 0.02 * i), 0.15 - 0.006 * i, -0.2, get_jitter(i)) for i in range(count)]
    return [Frame(WALK, cameras[i], cameras[max(i - 1, 0)], i, i) for i in range(count)]
