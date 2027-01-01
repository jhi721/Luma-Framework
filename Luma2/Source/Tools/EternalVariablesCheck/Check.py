"""DOOM Eternal: the console variables of ray tracing (RayVariables.hpp) and of the post process' queue (PostProcessQueue.hpp), the frame's start (Engine.hpp) and
the pause (PauseState.hpp), on the CPU. No game and no GPU.

    python Check.py [--game <the game's folder>] [--quiet] [--mutations]

With --game also: the game names none of the device extensions that frame generation's providers refuse (VulkanFrameGenerationProviders.hpp).

VariablesCheck.cpp, PostProcessQueueCheck.cpp and FrameStateCheck.cpp have the checks, and with --game the search in the game's executable, for all but the
variables of ray tracing also in its sandbox's. They are loaded as data and never run. --mutations: faults put into the headers on purpose, each of which has to fail. Needs Visual Studio."""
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

LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
GAME = os.path.join(LUMA2, "Source", "Games", "DOOM Eternal")
HEADERS = ["RayVariables.hpp", "PostProcessQueue.hpp", "PauseState.hpp", "Engine.hpp"]
EXECUTABLE = "DOOMEternalx64vk.exe"
PROVIDERS = os.path.join(LUMA2, "Source", "Core", "Effects", "FrameGeneration", "Vulkan", "VulkanFrameGenerationProviders.hpp")
SANDBOX = os.path.join("doomSandBox", "DOOMSandBox64vk.exe")

# Fault: (old, new, whether only the search in the executable can show it)
MUTATIONS = {
    "the quality from one read": ("find(Patterns::UPSCALE_QUALITY_CONSTANTS) == code.upscale_quality", "true", True),
    "SSR from one read": ("find(Patterns::SSR_CONSTANTS) == code.ssr", "true", True),
    "variables that may be the same": ("std::ranges::count(variables, variable) != 1", "false", True),
    "variables that may be unaligned": ("reinterpret_cast<uintptr_t>(variable) % alignof(std::byte*) != 0", "false", True),
    "variables anywhere": ("|| !IsVariable(variable) ||", "||", True),
    "the operand a byte off": ("GetOperand<std::byte*>(read, 3)", "GetOperand<std::byte*>(read, 4)", True),
    "a signature that fits elsewhere": ("0xF3, 0x0F, 0x10, 0x50, 0x0C, 0xE8, ANY, ANY, ANY, ANY, 0x80, 0x3D,\n   ANY, ANY, ANY, ANY, 0x01, 0x75", "0xF3, 0x0F, 0x10, 0x50, 0x0C, 0xE8, ANY, ANY, ANY, ANY, ANY, ANY,\n   ANY, ANY, ANY, ANY, ANY, ANY", True),
    "the smoothness isn't looked at": ("code.lod_bias, code.min_smoothness};", "code.lod_bias, &code};", True),
    "the smoothness of any number of the constant": ("0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x20", "0xF3, 0x0F, 0x11, 0x4C, 0x24, ANY", True),
    "the integer's place for the number": ("? 0xC : 0x8", "? 0x8 : 0xC", False),
    "a null object": ("return object ? ", "return true ? ", True),
    "the text that isn't read": ("            players = read_text(players);", "            players += 0;", False),
    "the text read while held": ("const bool gives_back = !wanted &&", "const bool gives_back =", False),
    "the text over a newer number": ("!wanted && current == held_number &&", "!wanted &&", False),
    "no second read of the text": ("gives_back ? read_text(players) : players", "players", False),
    "a text that is read by its pointer": ("ReadProcessMemory(process, text, characters.data(), size, nullptr)", "text || (std::memcpy(characters.data(), text, size), false)", False),
    "a read into the next page": ("PAGE_SIZE - reinterpret_cast<uintptr_t>(text) % PAGE_SIZE", "PAGE_SIZE", False),
    "a text up to its page's end": ("!end && size < characters.size() &&", "!end && size > characters.size() &&", False),
    "a text without its end": ("   if (!end)\n      return std::nullopt;\n", "   if (!end)\n      return Value(3);\n", False),
    "a number with more after it": ("&& last == end ?", "?", False),
    "a text that isn't a number": ("error == std::errc() &&", "", False),
    "Luma's own value as the player's": ("current == held_number ? players_number : current", "current", False),
    "a write by others that is ignored": ("current == held_number ?", "held_number != players_number ?", False),
    "one try": ("tries < 2", "tries < 1", False),
    "tries without an end": ("tries < 2", "tries < 1000", False),
    "a plain write": ("next != current && !variable.compare_exchange_strong(current, next)", "(variable.store(next), false)", False),
    "a lost write that counts as Luma's": ("compare_exchange_strong(current, next))\n            continue;", "compare_exchange_strong(current, next))\n            current = next;", False),
    "the player's value that isn't given back": (": players;\n         // Not", ": current;\n         // Not", False),
    "floats compared as numbers": ("current == held_number ?", "std::bit_cast<Value>(current) == std::bit_cast<Value>(held_number) ?", False),
    "memory that isn't checked": ("% alignof(Value) != 0 || !IsVariable(value)", "% alignof(Value) != 0 || !value", False),
    "an address that isn't aligned": ("reinterpret_cast<uintptr_t>(value) % alignof(Value) != 0 ||", "", False),
    "another variable with the first one's value": ("         held_number = players_number = 0;\n", "", False),
}
QUEUE_MUTATIONS = {
    "the read at any distance": ("read != choose_queue + 0x70", "!read", True),
    "the variable from one read": ("GetOperand<std::byte*>(swapchain_read, 3) != variable ||", "", True),
    "a variable that may be unaligned": ("reinterpret_cast<uintptr_t>(variable) % alignof(std::byte*) != 0 ||", "", True),
    "a variable anywhere": ("|| !IsVariable(variable)", "", True),
    "the operand a byte off": ("auto* const variable = GetOperand<std::byte*>(read, 3)", "auto* const variable = GetOperand<std::byte*>(read, 4)", True),
    "the swapchain's other variable": ("GetOperand<std::byte*>(swapchain_read, 3)", "GetOperand<std::byte*>(swapchain_read, 0x1A)", True),
    "a start that fits elsewhere": ("0x0F, 0xB6, 0x81, ANY, ANY, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0x88, 0x81", "ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY", True),
    "a compare that isn't looked at": ("0x83, 0xF9, 0x02, 0x7D", "0x83, 0xF9, ANY, 0x7D", True),
    "another value": ("std::optional(0)", "std::optional(1)", False),
    "held without frame generation": ("is_held ? std::optional(0) : std::nullopt", "std::optional(is_held ? 0 : 0)", False),
    "never held": ("is_held ? std::optional(0) : std::nullopt", "is_held ? std::optional<int32_t>() : std::nullopt", False),
}
PAUSE_MUTATIONS = {
    "the offset of the start alone": ("read_offset(cleared + 3) == location.paused_time &&", "", True),
    "the stop flag anywhere": ("is_stopped - location.paused_time < 0x2000", "is_stopped - location.paused_time < ~0u", True),
    "a map anywhere": ("is_consistent && IsVariable(location.map)", "is_consistent", True),
    "the map's operand a byte off": ("GetOperand<std::byte>(map, 3)", "GetOperand<std::byte>(map, 4)", True),
    "the offset of isClient": ("read_offset(is_server + 7)", "read_offset(is_server + 18)", True),
    "any state in the code": ("ANY, ANY, ANY, ANY, 0x03, 0x75", "ANY, ANY, ANY, ANY, ANY, 0x75", True),
    "a state that couldn't be read": ("read(map + location.state, parts.state) &&", "(read(map + location.state, parts.state) || true) &&", False),
    "a server that couldn't be read": ("read(map + location.is_server, parts.is_server) &&", "(read(map + location.is_server, parts.is_server) || true) &&", False),
    "a time that couldn't be read": ("&& read(map + location.paused_time, parts.paused_time)", "&& (read(map + location.paused_time, parts.paused_time) || true)", False),
    "a pointer that is followed": ("ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &size)", "(std::memcpy(&value, address, size = sizeof(value)), true)", False),
    "any state": ("parts->state == 3 &&", "", False),
    "a level that is being freed": ("parts->state == 3 &&", "parts->state >= 3 &&", False),
    "another player's match": ("parts->is_server == 1 &&", "", False),
    "any number for the server": ("parts->is_server == 1 &&", "parts->is_server != 0 &&", False),
    "the time's lower half": ("parts->paused_time != -1", "int32_t(parts->paused_time) != -1", False),
    "only a time above 0": ("parts->paused_time != -1", "parts->paused_time > 0", False),
    "the pause the other way round": ("parts->paused_time != -1", "parts->paused_time == -1", False),
}
FRAME_START_MUTATIONS = {
    "a call to anywhere": ("start && target && GetOperand<std::byte>(start, CALL + 1) == target ?", "start && target ?", True),
    "the target isn't looked for": ("start && target && GetOperand<std::byte>(start, CALL + 1) == target ?", "start && target != start ?", True),
    "a byte before the call": ("? start + CALL : nullptr", "? start + CALL - 1 : nullptr", True),
    "the engine's first": ("   frame_start.luma();\n   return frame_start.engine();", "   const uint64_t time = frame_start.engine();\n   frame_start.luma();\n   return time;", False),
    "no time": ("   return frame_start.engine();", "   frame_start.engine();\n   return 0;", False),
    "half of the time": ("   return frame_start.engine();", "   return uint32_t(frame_start.engine());", False),
    "the engine's isn't called": ("   return frame_start.engine();", "   return 0x123456789ABCDEF0;", False),
    "Luma's isn't called": ("   frame_start.luma();\n", "", False),
}

# Source: (the mutations by header, the least count of its checks)
CHECKS = {
    "VariablesCheck.cpp": ({HEADERS[0]: MUTATIONS}, 10),
    "PostProcessQueueCheck.cpp": ({HEADERS[1]: QUEUE_MUTATIONS}, 5),
    "FrameStateCheck.cpp": ({HEADERS[2]: PAUSE_MUTATIONS, HEADERS[3]: FRAME_START_MUTATIONS}, 33),
}


def check_extensions(executable):
    """A provider that refuses one of the device's extensions doesn't run in the game. All names in the executable, asked for or not."""
    with open(PROVIDERS, encoding="utf-8") as header:
        lists = re.findall(r"(\w+_REFUSED_EXTENSIONS) = \{(.*?)\};", header.read(), re.DOTALL)
    with open(executable, "rb") as file:
        named = set(re.findall(rb"\0(VK_[A-Z]+_[a-z0-9_]+)(?=\0)", file.read()))
    lines = [f"{'ok  ' if len(lists) == 2 and b'VK_KHR_swapchain' in named else 'FAIL'} extensions: both lists and the game's names are found"]
    for name, text in lists:
        # A macro is the name in capitals, but for the digits' places: compared without the lower dashes
        refused = [literal or macro for literal, macro in re.findall(r'"(VK_\w+)"|(VK_\w+)_EXTENSION_NAME', text)]
        hits = sorted(extension.decode() for extension in named if extension.decode().replace("_", "").lower() in {other.replace("_", "").lower() for other in refused})
        lines.append(f"{'ok  ' if refused and not hits else 'FAIL'} extensions: the game names none of the {len(refused)} in {name}{': ' + ', '.join(hits) if hits else ''}")
    return lines


def run(check, executables, mutated=None, replaced=None):
    """The lines of one source's checks, with code of the header `mutated` replaced"""
    _, least = CHECKS[check]
    with tempfile.TemporaryDirectory() as output:
        source = shutil.copy(os.path.join(HERE, check), output)
        for name in HEADERS:
            with open(os.path.join(GAME, name), encoding="utf-8") as header:
                code = header.read()
            if name == mutated:
                assert code.count(replaced[0]) == 1, replaced[0]
                code = code.replace(*replaced)
            with open(os.path.join(output, name), "w", encoding="utf-8") as header:  # Next to the source, so before the game's
                header.write(code)
        failed, printed = Native.run(output, [source, os.path.join(LUMA2, "Source", "Core", "System", "MemoryScan.cpp")], *executables, game="DOOM Eternal")
    if failed is None:
        return None, printed
    lines = [line for line in printed.splitlines() if line[:4] in ("ok  ", "FAIL")]
    is_complete = failed == sum(line.startswith("FAIL") for line in lines) and len(lines) >= least
    return lines + [f"{'ok  ' if is_complete else 'FAIL'} all of the checks ran: exit code {failed}"], printed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--game", help="the game's folder, for the search in its executable")
    parser.add_argument("--quiet", action="store_true", help="only what fails")
    parser.add_argument("--mutations", action="store_true")
    arguments = parser.parse_args()
    executables = []
    for name in (EXECUTABLE, SANDBOX):  # The sandbox's place is after the game's, so not without it
        path = os.path.join(arguments.game or "", name)
        if arguments.game and os.path.isfile(path) and (executables or name == EXECUTABLE):
            executables.append(path)
        else:
            print(f"skipped: the search in {name}, which isn't there (--game)")
    failures = []
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        jobs = {check: pool.submit(run, check, executables) for check in CHECKS}
        for check, job in jobs.items():
            lines, printed = job.result()
            if lines is None:
                lines = [f"FAIL {check} builds without warnings: {printed}"]
            failed = [line for line in lines if line.startswith("FAIL")]
            print("\n".join([*(failed if arguments.quiet else lines), f"{check}: {len(lines)} checks, {len(failed)} failures"]))
            failures += failed
        if arguments.mutations and not failures:
            jobs = {(header, text): pool.submit(run, check, executables, header, (old, new)) for check, (headers, _) in CHECKS.items() for header, mutations in headers.items() for text, (old, new, in_executable) in mutations.items() if executables or not in_executable}
            for (header, text), job in jobs.items():
                lines, printed = job.result()
                caught = [line[5:] for line in lines or [] if line.startswith("FAIL")]
                print(f"{'ok  ' if caught else 'FAIL'} mutation, {header}, {text}: " + (f"{len(caught)} checks fail, first: {caught[0]}" if caught else "not caught" if lines else "doesn't build: " + printed))
                failures += [] if caught else [text]
        if executables:
            lines = check_extensions(executables[0])
            failed = [line for line in lines if line.startswith("FAIL")]
            print("\n".join([*(failed if arguments.quiet else lines), f"extensions: {len(lines)} checks, {len(failed)} failures"]))
            failures += failed
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
