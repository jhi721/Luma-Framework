"""Runs a pixel or compute shader's SPIR-V on the CPU, on many pixels at once (numpy), so a check sees the same code the game's driver gets.

Only what DXC writes at -O3 for Luma's shaders: one function. A block runs for every pixel and a mask says which ones are in it, so a
group is past a barrier at once. A loop's blocks run again until no pixel is left in it. A compute shader with group shared memory needs whole groups."""
import struct

import numpy as np

F32 = np.float32
CONSTANT_OPS = {41, 42, 43, 44, 46}  # True, False, constant, composite, null


class Texture:
    """texels: height x width x 4. wrap: per axis, else clamped."""

    def __init__(self, texels, wrap=(False, False)):
        self.texels = np.asarray(texels, F32)
        self.height, self.width = self.texels.shape[:2]
        self.wrap = wrap

    def fetch(self, x, y):
        x = x % self.width if self.wrap[0] else np.clip(x, 0, self.width - 1)
        y = y % self.height if self.wrap[1] else np.clip(y, 0, self.height - 1)
        return self.texels[y, x]

    def sample(self, u, v):
        # In doubles, so a texel's center reads that texel alone. A NaN coordinate reads texel 0.
        x = np.nan_to_num(np.asarray(u, np.float64)) * self.width - 0.5
        y = np.nan_to_num(np.asarray(v, np.float64)) * self.height - 0.5
        x, y = np.broadcast_arrays(np.clip(x, -1e6, 1e6), np.clip(y, -1e6, 1e6))
        # The GPU's weights have 8 bits
        x, y = np.round(x * 256) / 256, np.round(y * 256) / 256
        x0, y0 = np.floor(x).astype(np.int64), np.floor(y).astype(np.int64)
        fx, fy = (x - x0)[..., None].astype(F32), (y - y0)[..., None].astype(F32)
        if not fx.any() and not fy.any():
            return self.fetch(x0, y0)
        top = self.fetch(x0, y0) * (1 - fx) + self.fetch(x0 + 1, y0) * fx
        bottom = self.fetch(x0, y0 + 1) * (1 - fx) + self.fetch(x0 + 1, y0 + 1) * fx
        return top * (1 - fy) + bottom * fy

    def gather(self, u, v, component, offsets):
        """The 4 texels a bilinear sample reads, in the APIs' order. With offsets, the first of these at each."""
        x = np.floor(np.round((np.asarray(u, np.float64) * self.width - 0.5) * 256) / 256).astype(np.int64)
        y = np.floor(np.round((np.asarray(v, np.float64) * self.height - 0.5) * 256) / 256).astype(np.int64)
        x, y = np.broadcast_arrays(x, y)
        return [self.fetch(x + i, y + j)[..., component] for i, j in offsets or ((0, 1), (1, 1), (1, 0), (0, 0))]


class PointTexture(Texture):
    """Its sampler reads the nearest texel"""

    def sample(self, u, v):
        # As above, NaN too. Between two texels the GPU's fixed point rounds down.
        x, y = (np.floor(np.round(np.clip(np.nan_to_num(np.asarray(c, np.float64)) * size, -1e6, 1e6) * 256) / 256) for c, size in ((u, self.width), (v, self.height)))
        return self.fetch(*np.broadcast_arrays(x.astype(np.int64), y.astype(np.int64)))


class Texture3D:
    """texels: depth x height x width x 4, clamped"""

    def __init__(self, texels):
        self.texels = np.asarray(texels, F32)

    def fetch(self, x, y, z):
        """NaN outside of it, where the API gives 0 or anything"""
        index = [np.asarray(c).astype(np.int64) for c in (z, y, x)]
        inside = np.logical_and.reduce([(i >= 0) & (i < size) for i, size in zip(index, self.texels.shape)])
        texels = self.texels[tuple(np.clip(i, 0, size - 1) for i, size in zip(index, self.texels.shape))]
        return np.where(inside[..., None], texels, F32(np.nan))

    def sample(self, *uvw):
        positions = np.broadcast_arrays(*(np.clip(np.nan_to_num(np.asarray(c, np.float64)) * size - 0.5, -1e6, 1e6) for c, size in zip(uvw, self.texels.shape[2::-1])))
        positions = [np.round(p * 256) / 256 for p in positions]
        total = 0
        for corner in range(8):
            weight, index = 1, []
            for axis, p in enumerate(positions):
                low, bit = np.floor(p), corner >> axis & 1
                weight = weight * ((p - low) if bit else 1 - (p - low))
                index.append(np.clip(low + bit, 0, self.texels.shape[2 - axis] - 1).astype(np.int64))
            total = total + self.texels[index[2], index[1], index[0]] * weight[..., None].astype(F32)
        return total


class PointSampler:
    """At a separate sampler's binding. Without one there the textures are filtered."""

    def view(self, texture):
        return PointTexture(texture.texels, texture.wrap)


class Shared:
    """A group shared array of vectors, NaN until it's written"""

    def __init__(self, length, components, group):
        self.group = group
        self.data = [np.full((group.max() + 1, length), np.nan, F32) for _ in range(components)]

    def load(self, index, mask):
        length = self.data[0].shape[1]
        assert (np.broadcast_to(index, mask.shape)[mask] < length).all(), "out of the shared array"
        index = np.minimum(index, length - 1)
        return [data[self.group, index] for data in self.data]

    def store(self, index, value, mask):
        index = np.broadcast_to(index, mask.shape)
        for data, component in zip(self.data, value):
            data[self.group[mask], index[mask]] = np.broadcast_to(component, mask.shape)[mask]


def _map(function, *values):
    if isinstance(values[0], list) or (len(values) > 1 and any(isinstance(v, list) for v in values)):
        size = max(len(v) for v in values if isinstance(v, list))
        return [_map(function, *(v[i] if isinstance(v, list) else v for v in values)) for i in range(size)]
    return function(*values)


def _dot(a, b):
    return sum((x * y for x, y in zip(a[1:], b[1:])), a[0] * b[0])


def _clamp(x, low, high):
    return np.fmin(np.fmax(x, low), high)


def _smoothstep(low, high, x):
    t = _clamp((x - low) / (high - low), F32(0), F32(1))
    return t * t * (3 - 2 * t)


UNARY = {
    127: lambda a: -a, 126: lambda a: -a, 168: np.logical_not, 156: np.isnan, 157: np.isinf, 200: np.invert,
    110: lambda a: np.nan_to_num(np.asarray(a)).astype(np.int32), 109: lambda a: np.nan_to_num(np.asarray(a)).astype(np.uint32),
    111: lambda a: np.asarray(a).astype(F32), 112: lambda a: np.asarray(a).astype(F32),
}
BINARY = {
    128: lambda a, b: a + b, 129: lambda a, b: a + b, 130: lambda a, b: a - b, 131: lambda a, b: a - b, 132: lambda a, b: a * b, 133: lambda a, b: a * b,
    134: lambda a, b: a // b, 136: lambda a, b: a / b, 137: lambda a, b: a % b,
    164: np.equal, 165: np.not_equal, 166: np.logical_or, 167: np.logical_and, 170: np.equal, 171: np.not_equal,
    172: np.greater, 173: np.greater, 174: np.greater_equal, 175: np.greater_equal, 176: np.less, 177: np.less, 178: np.less_equal, 179: np.less_equal,
    180: np.equal, 181: lambda a, b: ~(np.not_equal(a, b)), 182: lambda a, b: (a < b) | (a > b), 183: np.not_equal,
    184: np.less, 185: lambda a, b: ~(a >= b), 186: np.greater, 187: lambda a, b: ~(a <= b),
    188: np.less_equal, 189: lambda a, b: ~(a > b), 190: np.greater_equal, 191: lambda a, b: ~(a < b),
    194: lambda a, b: a >> np.asarray(b).astype(np.asarray(a).dtype), 195: lambda a, b: a >> np.asarray(b).astype(np.asarray(a).dtype),
    140: np.fmod, 141: np.mod,
    196: lambda a, b: a << np.asarray(b).astype(np.asarray(a).dtype), 197: lambda a, b: a | b, 198: lambda a, b: a ^ b, 199: lambda a, b: a & b,
}
# GLSL.std.450
EXTENDED = {
    1: np.round, 2: np.rint, 3: np.trunc, 4: np.abs, 5: np.abs, 6: np.sign, 8: np.floor, 9: np.ceil, 10: lambda a: a - np.floor(a),
    13: np.sin, 14: np.cos, 25: np.arctan2, 26: np.power, 27: np.exp, 28: np.log, 29: np.exp2, 30: np.log2, 31: np.sqrt, 32: lambda a: 1 / np.sqrt(a),
    37: np.fmin, 38: np.minimum, 39: np.minimum, 40: np.fmax, 41: np.maximum, 42: np.maximum, 43: _clamp, 44: np.clip, 45: np.clip,
    46: lambda a, b, t: a * (1 - t) + b * t, 48: lambda edge, x: np.where(x < edge, F32(0), F32(1)), 49: _smoothstep, 50: lambda a, b, c: a * b + c, 79: np.fmin, 80: np.fmax, 81: _clamp,
}


class Shader:
    def __init__(self, path):
        with open(path, "rb") as file:
            data = file.read()
        words = struct.unpack(f"<{len(data) // 4}I", data)
        assert words[0] == 0x07230203, path
        self.types, self.constants, self.names, self.member_names = {}, {}, {}, {}
        self.decorations, self.offsets, self.variables, self.blocks = {}, {}, {}, []
        self.local_size = None
        position = 5
        while position < len(words):
            size, op = words[position] >> 16, words[position] & 0xFFFF
            self._add(op, words[position + 1:position + size])
            position += size

    def _add(self, op, w):
        text = lambda words: struct.pack(f"<{len(words)}I", *words).split(b"\0")[0].decode()
        if op == 5:
            self.names[w[0]] = text(w[1:])
        elif op == 6:
            self.member_names[w[0], w[1]] = text(w[2:])
        elif op == 16 and w[1] == 17:
            self.local_size = w[2:]
        elif op == 71:
            self.decorations.setdefault(w[0], {})[w[1]] = w[2] if len(w) > 2 else True
        elif op == 72 and w[2] == 35:
            self.offsets[w[0], w[1]] = w[3]
        elif 19 <= op <= 33:
            self.types[w[0]] = (op, w[1:])
        elif op in CONSTANT_OPS:
            self.constants[w[1]] = self._constant(op, w)
        elif op == 1:
            self.constants[w[1]] = self._zero(w[0])
        elif op == 59 and not self.blocks:
            self.variables[w[1]] = (w[0], w[2])
        elif op == 248:
            self.blocks.append((w[0], []))
        elif self.blocks:
            self.blocks[-1][1].append((op, w))

    def _zero(self, type_id):
        op, w = self.types[type_id]
        if op in (23, 24, 28):
            return [self._zero(w[0]) for _ in range(w[1] if op != 28 else int(self.constants[w[1]]))]
        if op == 30:
            return [self._zero(member) for member in w]
        return {20: np.bool_, 21: np.int32 if op == 21 and w[1] else np.uint32, 22: F32}[op](0)

    def _constant(self, op, w):
        if op == 46:
            return self._zero(w[0])
        if op in (41, 42):
            return np.bool_(op == 41)
        if op == 44:
            return [self.constants[i] for i in w[2:]]
        kind, info = self.types[w[0]]
        return np.frombuffer(struct.pack("<I", w[2]), F32 if kind == 22 else (np.int32 if info[1] else np.uint32))[0]

    # ---- Reflection ----

    def bindings(self):
        """{(set, binding): kind}, the uniform buffers with their members' offsets"""
        found = {}
        for variable, (pointer, storage) in self.variables.items():
            decorations = self.decorations.get(variable, {})
            if 33 not in decorations:
                continue
            type_id = self.types[pointer][1][1]
            op, w = self.types[type_id]
            kind = {25: "image", 26: "sampler", 27: "combined image and sampler"}.get(op)
            if op == 25 and w[5] == 2:
                kind = ("storage image", w[6])
            if op == 30:
                kind = ("buffer",) + tuple(self.offsets[type_id, i] for i in range(len(w)))
            found[decorations.get(34, 0), decorations[33]] = kind
        return found

    def locations(self, storage):
        return sorted(self.decorations[v][30] for v, (_, s) in self.variables.items() if s == storage and 30 in self.decorations.get(v, {}))

    def pack(self, binding, values):
        """A uniform buffer's bytes from {member name: value}, for Luma's cbuffer. The nested structs' members too."""
        data = bytearray(4096)
        used = set()

        def write(type_id, base):
            for i, member in enumerate(self.types[type_id][1]):
                name, offset = self.member_names[type_id, i], base + self.offsets[type_id, i]
                if self.types[member][0] == 30:
                    write(member, offset)
                elif name in values:
                    value = values[name]
                    kind = np.uint32 if self.types[member][0] == 21 else F32
                    data[offset:offset + 4 * np.size(value)] = np.asarray(value, kind).tobytes()
                    used.add(name)

        for variable, (pointer, _) in self.variables.items():
            decorations = self.decorations.get(variable, {})
            if (decorations.get(34, 0), decorations.get(33)) == binding:
                write(self.types[pointer][1][1], 0)
        assert used == set(values), f"not in the shader's buffer: {set(values) - used}"
        return bytes(data)

    # ---- Running ----

    def _read(self, data, type_id, offset):
        op, w = self.types[type_id]
        if op == 23:
            return [self._read(data, w[0], offset + 4 * i) for i in range(w[1])]
        if op == 30:
            return [self._read(data, member, offset + self.offsets[type_id, i]) for i, member in enumerate(w)]
        if op == 28:
            return [self._read(data, w[0], offset + self.decorations[type_id][6] * i) for i in range(int(self.constants[w[1]]))]
        words = np.frombuffer(data, np.uint32)  # An offset of its own per pixel is within the data where the mask is
        return words[np.clip(offset // 4, 0, len(words) - 1)].view(F32 if op == 22 else (np.int32 if w[1] else np.uint32))

    def run(self, count, buffers, textures, position, inputs=None):
        """The outputs, {location: count x 4}, a storage image's by "image" (the last one) and by ("image", binding). self.discarded: the pixels that were. position: the pixel's, or a compute shader's id. buffers and textures by (set, binding) or, in set 0, the binding."""
        key = lambda d: d[33] if d.get(34, 0) == 0 else (d[34], d[33])
        values = dict(self.constants)
        self.written = {}
        self.discarded = np.zeros(count, bool)
        memory, pointers, outputs = {}, {}, {}
        if self.local_size:
            local = [np.broadcast_to(p % size, (count,)).astype(np.uint32) for p, size in zip(position, self.local_size)]
            groups = [np.broadcast_to(p // size, (count,)).astype(np.uint32) for p, size in zip(position, self.local_size)]
            built_in = {26: groups, 27: local, 28: position, 29: local[0] + local[1] * self.local_size[0]}
        for variable, (pointer, storage) in self.variables.items():
            decorations = self.decorations.get(variable, {})
            type_id = self.types[pointer][1][1]
            if storage == 1:
                if 11 not in decorations:
                    memory[variable] = inputs[decorations[30]]
                else:
                    memory[variable] = built_in[decorations[11]] if self.local_size else position
            elif storage == 4:
                kind, info = self.types[type_id]
                assert kind == 28 and self.types[info[0]][0] == 23, "shared memory but an array of vectors"
                memory[variable] = Shared(int(self.constants[info[1]]), self.types[info[0]][1][1], (groups[0] + groups[1] * (groups[0].max() + 1)).astype(np.int64))
            elif storage == 3:
                outputs[decorations[30]] = variable
                memory[variable] = self._zero(type_id)
            elif self.types[type_id][0] == 30:
                pointers[variable] = (buffers[key(decorations)], type_id, 0)
            elif 33 in decorations:
                is_storage = self.types[type_id][0] == 25 and self.types[type_id][1][5] == 2
                memory[variable] = ("image", key(decorations)) if is_storage else textures.get(key(decorations))
            else:
                memory[variable] = self._zero(type_id)
        edges = {self.blocks[0][0]: [(None, np.ones(count, bool))]}
        places = {label: i for i, (label, _) in enumerate(self.blocks)}
        repeated = set()  # Blocks of loops, whose values stay what they were for the pixels that have left
        self.position, self.textures = position, textures
        with np.errstate(all="ignore"):
            place = 0
            while place < len(self.blocks):
                label, instructions = self.blocks[place]
                place += 1
                again = None
                incoming = edges.pop(label, [])
                mask = np.zeros(count, bool)
                for _, edge in incoming:
                    mask |= edge
                if not mask.any():
                    # What it would have set is read by no pixel
                    for op, w in instructions:
                        if len(w) > 1 and w[0] in self.types and op != 59:
                            values.setdefault(w[1], self._zero(w[0]) if self.types[w[0]][0] in (20, 21, 22, 23, 24) else None)
                    continue
                for op, w in instructions:
                    old = values.get(w[1]) if label in repeated and len(w) > 1 and w[0] in self.types else None
                    targets = self._execute(op, w, values, memory, pointers, incoming, mask, count)
                    if old is not None and values[w[1]] is not old and not isinstance(old, tuple):
                        values[w[1]] = _map(lambda new, last: np.where(mask, new, last), values[w[1]], old)
                    for target, edge in targets or ():
                        if places[target] < place and not edge.any():
                            continue
                        edges.setdefault(target, []).append((label, edge))
                        if places[target] < place:
                            again = places[target]
                if again is not None:
                    repeated.update(other for other, _ in self.blocks[again:place])
                    place = again
        full = lambda value: np.stack([np.broadcast_to(np.asarray(c, F32), (count,)) for c in (value if isinstance(value, list) else [value])], -1)
        found = {location: full(memory[variable]) for location, variable in outputs.items()}
        for image, value in self.written.items():
            found[image] = found["image"] = full(value)
        return found

    def _execute(self, op, w, values, memory, pointers, incoming, mask, count):
        v = lambda i: values[w[i]]
        if op in (8, 56, 224, 225, 246, 247, 253, 255):  # Lines, ends, barriers and merges
            return None
        if op == 252:
            self.discarded |= mask
            return None
        if op == 249:
            return [(w[0], mask)]
        if op == 250:
            condition = np.broadcast_to(v(0), (count,))
            return [(w[1], mask & condition), (w[2], mask & ~condition)]
        if op == 251:
            selector, left, targets = v(0), mask, []
            for literal, target in zip(w[2::2], w[3::2]):
                hit = left & (selector == literal)
                targets.append((target, hit))
                left = left & ~hit
            return targets + [(w[1], left)]
        if op == 99:  # To the invocation's own texel
            texel = list(v(2)) if isinstance(v(2), list) else [v(2)]
            self.written[v(0)] = _map(lambda new, old: np.where(mask, new, old), (texel + [F32(1)] * 3)[:4], self.written.get(v(0)) or [F32(np.nan)] * 4)
            return None
        if op == 62:
            if w[0] in pointers and isinstance(memory.get(pointers[w[0]][0]), Shared):
                memory[pointers[w[0]][0]].store(pointers[w[0]][1][0], v(1), mask)
                return None
            merge = lambda new, old: np.where(mask, new, old)
            if w[0] in memory:
                memory[w[0]] = _map(merge, v(1), memory[w[0]])
                return None
            variable, indices = pointers[w[0]]
            assert len(indices) == 1, "a store to a part of a part of a variable"
            # Not in place: a value loaded before keeps what it had
            memory[variable] = [_map(merge, v(1), part) if i == int(indices[0]) else part for i, part in enumerate(memory[variable])]
            return None
        result = w[1]
        if op == 59:
            memory[result] = self._zero(self.types[w[0]][1][1])
        elif op == 65 and w[2] in memory:
            pointers[result] = (w[2], [values[index] for index in w[3:]])
        elif op == 65:
            data, type_id, offset = pointers[w[2]]
            for index in w[3:]:
                index = values[index]
                struct_op, members = self.types[type_id]
                index = int(index) if struct_op == 30 or np.ndim(index) == 0 else np.asarray(index).astype(np.int64)
                stride = self.decorations[type_id][6] if struct_op in (28, 29) else 4
                offset = offset + (self.offsets[type_id, index] if struct_op == 30 else stride * index)
                type_id = members[index] if struct_op == 30 else members[0]
            pointers[result] = (data, type_id, offset)
        elif op == 61:
            if w[2] in memory:
                values[result] = memory[w[2]]
            elif len(pointers[w[2]]) == 3:
                values[result] = self._read(*pointers[w[2]])
            else:
                variable, indices = pointers[w[2]]
                value = memory[variable]
                if isinstance(value, Shared):
                    values[result] = value.load(indices[0], mask)
                    return None
                for index in indices:
                    # An index of its own per pixel
                    value = value[int(index)] if np.ndim(index) == 0 else _map(lambda *items: np.choose(index, items, mode="clip"), *value)
                values[result] = value
        elif op == 245:
            pairs = {label: value for value, label in zip(w[2::2], w[3::2])}
            merged = None
            for label, edge in incoming:
                value = values[pairs[label]]
                merged = value if merged is None else _map(lambda new, old: np.where(edge, new, old), value, merged)
            values[result] = merged
        elif op == 80:
            parts = []
            for i in w[2:]:
                value = values[i]
                flat = self.types[w[0]][0] == 23 and isinstance(value, list)
                parts.extend(value if flat else [value])
            values[result] = parts
        elif op == 81:
            value = v(2)
            for index in w[3:]:
                value = value[index]
            values[result] = value
        elif op == 82:
            assert len(w) == 5
            value = list(v(3))
            value[w[4]] = v(2)
            values[result] = value
        elif op == 79:
            both = list(v(2)) + list(v(3))
            values[result] = [both[i] if i != 0xFFFFFFFF else F32(0) for i in w[4:]]
        elif op == 86:
            values[result] = v(2) if v(3) is None else v(3).view(v(2))
        elif op == 100:
            values[result] = v(2)
        elif op in (87, 88):
            texels = v(2).sample(*(v(3) if isinstance(v(2), Texture3D) else v(3)[:2]))
            values[result] = [texels[..., i] for i in range(4)]
        elif op in (95, 98):
            texture = self.textures[v(2)[1]] if op == 98 else v(2)
            texels = texture.fetch(*np.broadcast_arrays(*(np.asarray(c).astype(np.int64) for c in v(3)[:3 if isinstance(texture, Texture3D) else 2])))
            values[result] = [texels[..., i] for i in range(4)]
        elif op == 96:
            assert len(w) == 5 or w[5] == 32, "an operand but ConstOffsets"
            values[result] = v(2).gather(*v(3)[:2], int(v(4)), v(6) if len(w) > 5 else None)
        elif op in (103, 104):
            values[result] = [np.uint32(v(2).width), np.uint32(v(2).height)]
        elif op == 142 or op == 143:
            values[result] = [_map(lambda c: c * v(3), row) for row in v(2)]
        elif op == 144:  # Vector times matrix: the matrix is its columns
            values[result] = [_dot(v(2), column) for column in v(3)]
        elif op == 145:
            columns = v(2)
            values[result] = [_dot([column[i] for column in columns], v(3)) for i in range(len(columns[0]))]
        elif op == 146:
            values[result] = [[_dot([row[i] for row in v(2)], column) for i in range(len(v(2)[0]))] for column in v(3)]
        elif op == 148:
            values[result] = _dot(v(2), v(3))
        elif op in (154, 155):
            values[result] = (np.logical_or if op == 154 else np.logical_and).reduce(np.broadcast_arrays(*v(2)))
        elif op == 169:
            condition, a, b = v(2), v(3), v(4)
            values[result] = _map(np.where, condition, a, b) if isinstance(condition, list) or isinstance(a, list) else np.where(condition, a, b)
        elif op == 346:  # The other pixel of a pair, for a grid of whole groups in rows and a subgroup of 16 or more: 1 is in x, 8 in y
            assert int(v(4)) in (1, 8)
            columns = int(np.max(self.position[0])) + 1
            neighbor = (self.position[1] ^ (int(v(4)) >> 3)).astype(np.int64) * columns + (self.position[0] ^ (int(v(4)) & 1))
            values[result] = np.broadcast_to(v(3), (count,))[neighbor]
        elif op == 124:
            kind = self.types[w[0]]
            kind = self.types[kind[1][0]] if kind[0] == 23 else kind
            dtype = F32 if kind[0] == 22 else (np.int32 if kind[1][1] else np.uint32)
            values[result] = _map(lambda a: np.asarray(a).view(dtype), v(2))
        elif op == 12:
            arguments = [values[i] for i in w[4:]]
            if len(arguments) == 3 and w[3] == 4:  # AMD's "FMax3AMD": with one argument it's GLSL's absolute value
                values[result] = np.fmax(np.fmax(arguments[0], arguments[1]), arguments[2])
            elif w[3] == 66:
                values[result] = np.sqrt(_dot(arguments[0], arguments[0]))
            elif w[3] == 67:
                difference = _map(lambda a, b: a - b, *arguments)
                values[result] = np.sqrt(_dot(difference, difference))
            elif w[3] == 68:
                (a, b, c), (d, e, f) = arguments
                values[result] = [b * f - c * e, c * d - a * f, a * e - b * d]
            elif w[3] == 64:
                values[result] = [((np.asarray(arguments[0]) >> np.uint32(shift)) & np.uint32(255)).astype(F32) / F32(255) for shift in (0, 8, 16, 24)]
            elif w[3] == 69:
                length = np.sqrt(_dot(arguments[0], arguments[0]))
                values[result] = [c / length for c in arguments[0]]
            else:
                values[result] = _map(EXTENDED[w[3]], *arguments)
        elif op in UNARY:
            values[result] = _map(UNARY[op], v(2))
        elif op in BINARY:
            values[result] = _map(BINARY[op], v(2), v(3))
        else:
            raise NotImplementedError(f"SPIR-V opcode {op}")
        return None
