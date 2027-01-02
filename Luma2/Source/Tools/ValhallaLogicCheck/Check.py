"""Assassin's Creed Valhalla: what Luma decides at the game's TAA (TaaLogic.hpp), on the CPU. No game and no GPU.

    python Check.py [--dump <acv_taa_constants.bin>] [--quiet] [--mutations]

Each shader that Luma takes or leaves at 100% (TaaShaders.hpp, Main.cpp) against Declared.txt: its textures in space2 and whether it has the view's constants,
from the disassembly. LogicCheck.cpp runs on Frames.bin, frames of the setting TAADumpConstants: play, the skill tree, the world map and the switches between them. --dump: on a whole
dump instead. --mutations: faults put into the header on purpose, each of which has to fail. Needs Visual Studio."""
import argparse
import concurrent.futures
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402

GAME = "Assassin's Creed Valhalla"
SOURCE = os.path.join(HERE, "..", "..", "Games", GAME)
HEADER = os.path.join(SOURCE, "TaaLogic.hpp")
# What a class of shaders has: t1 (motion vectors), t2 (depth), the view's constants. And who takes it in Main.cpp.
CLASSES = {
    "TAA_PS": ((True, True, True), "OnTaa"),
    "TAA_CAMERA_MOTION_PS": ((False, True, True), "OnTaa"),
    "TAA_SKY_PS": ((False, False, True), "OnTaa"),
    "TAA_REPROJECTED_PS": ((False, False, False), "OnOtherTaa"),
}
# The fault: what it replaces in the header, and with what
MUTATIONS = {
    "the current camera in place of the last one": ("apply(38, world)", "apply(30, world)"),
    "rows of x and y swapped": ("rows[1][column] = apply(39, world)", "rows[1][column] = -apply(39, world)"),
    "w from the z row": ("apply(41, world)", "apply(40, world)"),
    "view to world without its translation": ("apply(8, view), view[3]}", "apply(8, view), 0.0}"),
    "the near plane in place of the far one": ("constants.view[54][1], 1.0", "1.0, 1.0"),
    "rows in the wrong order for the shader": ("frame.inputs[row * 4 + column]", "frame.inputs[column * 4 + row]"),
    "no room for rounding": ("FAR_MARGIN = 1.f / 1024.f", "FAR_MARGIN = -1e-6f"),
    "too much room": ("FAR_MARGIN = 1.f / 1024.f", "FAR_MARGIN = 1.f / 16.f"),
    "the depth's near plane as if the far one were endless": ("scale / (1.f - offset)", "scale"),
    "the far plane given to the upscaler": ("   frame.inputs[17] = frame.near_plane;", "   frame.far_plane = far_plane;\n   frame.inputs[17] = frame.near_plane;"),
    "the margin in the far depth's inverse": ("1.f / far_plane", "1.f / frame.inputs[16]"),
    "near pixels with the sky's motion": ("rows[0][3] = apply(38, moved);", ""),
    "the camera's way backwards": ("double(constants.view[2][i]) - constants.view[3][i]", "double(constants.view[3][i]) - constants.view[2][i]"),
    "the camera's way from the matrices": ("rows[0][3] = apply(38, moved);", "rows[0][3] = apply(38, {constants.view[6][3], constants.view[7][3], constants.view[8][3], 1.0});"),
    "the sky first as with motion vectors": ("if (bindings.variant == Variant::Sky)", "if (false)"),
    "motion vectors asked of shaders without": (" || bindings.variant == Variant::CameraMotion", ""),
    "the classes of the sky and the camera's motion swapped": ("TAA_SKY_PS, pixel_shader))\n      return Variant::Sky", "TAA_CAMERA_MOTION_PS, pixel_shader))\n      return Variant::Sky"),
    "the camera's shaders as if with motion vectors": ("? Variant::CameraMotion : Variant::MotionVectors", "? Variant::MotionVectors : Variant::CameraMotion"),
    "t1 of every shader read": ("return variant == Variant::MotionVectors;", "return true;"),
    "no texture as the placeholder": ("motion_size && !has_vectors", "!has_vectors"),
    "any texture as motion vectors": ("has_vectors = motion_size == color_size", "has_vectors = motion_size.has_value()"),
    "an infinite far plane": ("offset == 0.f ? FLT_MAX : std::min(scale / -offset, FLT_MAX)", "scale / -offset"),
    "the placeholder read as motion vectors": ("frame.inputs[19] = has_motion ? 1.f : 0.f", "frame.inputs[19] = 1.f"),
    "half the field of view": ("2.f * std::atan", "1.f * std::atan"),
    "the seed and the amplitude swapped": ("taa[4][0], taa[3][2], 0.f}", "taa[3][2], taa[4][0], 0.f}"),
    "a camera that isn't finite": ("return std::isfinite(value); })", "return !std::isnan(value) || true; })"),
    "a jitter that isn't one": ("std::abs(frame.jitter[1]) <= 1.f", "true"),
    "the counter read as a float": ("std::bit_cast<uint32_t>(constants.view[0][0])", "uint32_t(constants.view[0][0])"),
    "below 100% taken": ("output[0] != input[0] || output[1] != input[1] || ", ""),
    "the output's size not compared": ("output[1] != float(bindings.output_size.y)", "false"),
    "no motion vectors taken": ("!has_motion || ", ""),
    "8 bits as PQ": ("!is_8_bit_target && ", ""),
    "a frame told by the jitter alone": ("current.jitter_and_seed != key.jitter_and_seed", "current.jitter_and_seed[0] != key.jitter_and_seed[0]"),
    "a present ends the frame": ("key.present > current.present + 1", "key.present != current.present"),
    "the same constants for ever one frame": (" || key.present > current.present + 1", ""),
    "another list skipped": ("return Answer::OtherList;", "return is_drawn ? Answer::Skip : Answer::Leave;"),
    "another output skipped": ("return Answer::OtherOutput;", "return is_drawn ? Answer::Skip : Answer::Leave;"),
    "a refused frame skipped": ("is_drawn ? Answer::Skip : Answer::Leave", "Answer::Skip"),
    "the history kept over the game's frames": ("was_drawn = is_drawn && !is_interrupted", "was_drawn = (was_drawn || is_drawn) && !is_interrupted"),
    "no interruptions": ("was_drawn = is_drawn && !is_interrupted", "was_drawn = is_drawn"),
    "interrupted for ever": ("         is_interrupted = false;\n", ""),
    "gaps in the counter": (" && frame.counter - counter <= 1", ""),
    "HDR and SDR in one history": (" && is_pq == history_is_pq", ""),
    "no reset with the placeholder": ("return is_placeholder || ", "return "),
    "no reset with new textures": ("has_new_textures || ", ""),
    "no reset with the game's": ("frame.has_new_history || ", ""),
    "one weight for the game's reset": ("taa[4][3] == 1.f && taa[5][0] == 1.f", "taa[4][3] == 1.f"),
    "another list's dither": ("last.list != moment.list || ", ""),
    "the last frame's dither": ("(last.counter && moment.counter && last.counter != moment.counter)", "false"),
    "a dither for ever": ("moment.present <= last.present + 1", "true"),
    "a dither taken twice": ("      last = {};\n", ""),
    "a forgotten counter": ("moment.counter || is_first ? moment.counter : last.counter", "moment.counter"),
}


def check_shaders(shaders, main):
    """What is wrong with the classes"""
    with open(os.path.join(HERE, "Declared.txt"), encoding="utf-8") as file:
        declared = {name: (textures.split(","), view == "view") for name, textures, view in map(str.split, file)}
    wrong, seen = [], []
    for name, (expected, handler) in CLASSES.items():
        array = re.search(rf"std::array<uint32_t, (\d+)> {name} = {{(.*?)}};", shaders, re.S)
        if not array:
            wrong.append(f"{name} isn't there")
            continue
        hashes = re.findall(r"0x\w{8}", array[2])
        seen += hashes
        if len(hashes) != int(array[1]):
            wrong.append(f"{name} has {len(hashes)} of its {array[1]}")
        for shader in hashes:
            textures, has_view = declared.get(shader, ([], None))
            if ("1" in textures, "2" in textures, has_view) != expected:
                wrong.append(f"{shader} in {name} has t{','.join(textures)} and {'the' if has_view else 'no'} view constants")
        if re.findall(rf"{{Valhalla::{name}, &(\w+)}}", main) != [handler]:
            wrong.append(f"{name} isn't {handler}'s")
    wrong += [f"{shader} is in {seen.count(shader)} classes" for shader in declared if seen.count(shader) != 1]
    return wrong


def check_all_shaders():
    """Lines as LogicCheck.cpp prints them: of the classes, and of faults put into them"""
    with open(os.path.join(SOURCE, "TaaShaders.hpp"), encoding="utf-8") as file:
        shaders = file.read()
    with open(os.path.join(SOURCE, "Main.cpp"), encoding="utf-8") as file:
        main = file.read()
    wrong = check_shaders(shaders, main)
    lines = [f"FAIL the classes of the shaders: {line}" for line in wrong] or ["ok   every shader at 100% is in the one class of what it declares"]
    # One of the camera's among those with motion vectors, one left out, and the reprojected ones taken
    moved = shaders.replace("0xA72D654C", "0x8F810811", 1) if shaders.find("0xA72D654C") < shaders.find("0x8F810811") else ""
    faults = {
        "two shaders swapped": (moved and moved[::-1].replace("0x8F810811"[::-1], "0xA72D654C"[::-1], 1)[::-1], main),
        "a shader left out": (shaders.replace("   0x8F810811,\n", "", 1), main),
        "the reprojected history taken": (shaders, main.replace("TAA_REPROJECTED_PS, &OnOtherTaa", "TAA_REPROJECTED_PS, &OnTaa")),
    }
    for name, texts in faults.items():
        found = texts != (shaders, main) and check_shaders(*texts)
        lines.append(f"{'ok  ' if found else 'FAIL'} the classes of the shaders find {name}")
    return lines


def run(frames, mutation=None):
    """None where it doesn't build, else the lines that it prints"""
    with tempfile.TemporaryDirectory() as output:
        source = shutil.copy(os.path.join(HERE, "LogicCheck.cpp"), output)
        with open(HEADER, encoding="utf-8") as file:
            header = file.read()
        if mutation:
            if header.count(mutation[0]) != 1:
                return [f"FAIL to mutate: {header.count(mutation[0])} matches"]
            header = "#pragma warning(disable : 4100 4189) // What the fault leaves unused\n" + header.replace(*mutation)
        # Next to the source: before the game's own
        with open(os.path.join(output, "TaaLogic.hpp"), "w", encoding="utf-8") as file:
            file.write(header)
        code, text = Native.run(output, [source], frames, game=GAME)
        if code is None:
            print(text)
            return None
        lines = text.splitlines()
        failed = sum(line.startswith("FAIL") for line in lines)
        return lines if code == failed else [*lines, f"FAIL: exit code {code}"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dump", default=os.path.join(HERE, "Frames.bin"))
    parser.add_argument("--mutations", action="store_true")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    arguments = parser.parse_args()
    frames = os.path.abspath(arguments.dump)
    lines = run(frames)
    if lines is None:
        print("FAIL LogicCheck.cpp doesn't build")
        return 1
    lines = check_all_shaders() + lines
    failures = [line for line in lines if line.startswith("FAIL")]
    print("\n".join(failures if arguments.quiet else lines))
    print(f"{len(lines)} checks, {len(failures)} failures")
    if arguments.mutations and not failures:
        with concurrent.futures.ThreadPoolExecutor(6) as pool:
            jobs = {text: pool.submit(run, frames, mutation) for text, mutation in MUTATIONS.items()}
            for text, job in jobs.items():
                result = job.result()
                caught = [line for line in result or [] if line.startswith("FAIL ") and "to mutate" not in line]
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {text}: {caught[0][5:] if caught else result and result[-1]}")
                failures += [] if caught else [text]
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
