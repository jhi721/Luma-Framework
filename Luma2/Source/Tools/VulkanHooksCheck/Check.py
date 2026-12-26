"""Whether the Vulkan hooks still do what they did before their logic moved to Handlers\\Vulkan (see Run.cmd)

Usage: Check.py [groups that are done, or all] [--order] [--core=<another checkout's Luma2/Source/Core>] [--record]
--order: also tells where the calls come in another order than before. It's by the text, so an early return or a lambda can move one without a change: read them.
--record: writes Baseline.json from the sources of --core, for a change of what the hooks do. Not while the logic moves.

It reads the code as the compiler's preprocessor leaves it, so what a macro made and what a template or a function makes now compare. From each detour it follows
the functions of Hooks\\Vulkan and Handlers\\Vulkan by their names.
"""
import glob
import json
import os
import re
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(TOOLS, "VulkanCaptureTest"))
from Builds import CORE, run_tool

BASELINE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "Baseline.json")
BUILDS = {"Development": "/DDEVELOPMENT=1", "Publishing": "/DPUBLISHING=1"}
# Whose files are whose while the logic moves. A new file of a group's goes here by its name's start.
GROUPS = {"A": ("VulkanBind", "VulkanDraw"), "B": ("VulkanPass", "VulkanCopy"), "C": ("VulkanState",), "D": ("VulkanShader", "VulkanImage"),
          "E": ("VulkanMemory", "VulkanDescriptor", "VulkanCommandBuffer"), "F": ("VulkanHooks", "VulkanFeatureHooks", "VulkanSplitHooks", "VulkanRequirements")}
# Core's folders with features, which are the roots of their namespaces too
FEATURES = {"Compatibility", "DeviceData", "Display", "Draw", "Effects", "Engine", "Game", "Mcp", "Notifications", "Profile", "Resources", "Settings", "Shaders", "Trace", "Tracking", "UI", "Validation"}
SIGNATURE_HEADERS = {"Display/Vulkan/VulkanSwapchain.hpp"}  # Of types that a handler takes
LAYERS = {"VulkanSplitHooks.cpp": ("Tracking", "Tracking/Vulkan/VulkanSplitCommands.hpp")}  # The feature a hook file is the lower half of: its calls are Luma's too
ENTRIES = ("LookupInstanceDetour", "LookupDeviceDetour", "LookupFrameGenerationDetour", "LookupFeatureDetour", "GetFeatureExportHooks", "ReportUnfollowed", "InstallVulkan", "LoadSplitFunctions", "RedirectCommands", "LookupSplitDetour", "GetSplitExportHooks",
           "RememberUnknownCommand", "GetUnknownCommands")  # Besides the detours
TOKEN = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[A-Za-z_]\w*|\d[\w.\']*|::|->\*?|\.\*|&&|\|\||[^\s\w]')
# Members of the standard's types: how a function keeps its values isn't what it does
STANDARD = {"append_range", "assign", "at", "back", "begin", "clear", "contains", "data", "emplace", "emplace_back", "empty", "end", "erase", "find", "first", "front", "get", "has_value", "insert",
            "load", "pop_back", "push_back", "reserve", "reset", "resize", "second", "size", "size_bytes", "store", "subspan", "test", "exchange", "none", "lock", "unlock"}
RUNNERS = {"Game::CommandEvents::Vulkan::Notify", "Game::Registry::GetVulkanEvents"}  # The events are named beside them
LOOKUP = "Tracking::Vulkan::FindCommandBuffer"
LUMA_OBJECTS = {"samplers", "set_layouts", "pipeline_layouts", "images", "image_views", "buffer_views", "framebuffers", "update_templates", "pipelines", "uploads"}


def read(path):
    with open(path, encoding="utf-8") as file:
        return file.read()


def list_sources(core):
    """The hooks' and the handlers', what the others' macros come from first"""
    paths = [path for folder in ("Hooks", "Handlers") for path in glob.glob(os.path.join(core, folder, "Vulkan", "*.[ch]pp"))]
    return sorted(paths, key=lambda path: (path.endswith(".cpp"), os.path.basename(path) != "VulkanFunctions.hpp", path))


def preprocess(core, define):
    """The tokens of each file, with the macros expanded. Without the includes: only Luma's own macros count, and they are in these files."""
    paths = list_sources(core)
    text = "".join(f"LUMA_FILE_{i};\n" + re.sub(r"^[ \t]*#[ \t]*(include|pragma).*$", "", read(path), flags=re.MULTILINE) + "\n" for i, path in enumerate(paths))
    with tempfile.TemporaryDirectory() as folder:
        source = os.path.join(folder, "Hooks.cpp")
        with open(source, "w", encoding="utf-8") as file:
            file.write(text)
        run_tool("x64", ["cl", "/nologo", "/P", "/EP", "/Zc:preprocessor", "/std:c++latest", "/utf-8", define, "/D_WIN64", "/DLUMA_USE_SR_BRIDGE=1", "/FiHooks.i", source], folder)
        expanded = read(os.path.join(folder, "Hooks.i"))
    parts = re.split(r"LUMA_FILE_(\d+);", expanded)[1:]
    return {os.path.basename(paths[int(index)]): TOKEN.findall(part) for index, part in zip(parts[::2], parts[1::2])}


def find_end(tokens, start):
    """After the bracket that closes the one at `start`"""
    opening = tokens[start]
    closing = {"(": ")", "{": "}", "[": "]", "<": ">"}[opening]
    depth = 0
    for i in range(start, len(tokens)):
        if tokens[i] == opening:
            depth += 1
        elif tokens[i] == closing:
            depth -= 1
            if depth == 0:
                return i + 1
    return len(tokens)


def find_functions(tokens):
    """(name, its parameters and its body) of each function that is defined"""
    found, declared, i = [], 0, 0
    while i < len(tokens):
        token = tokens[i]
        if token in ("}", ";"):
            declared = i + 1
        elif token == "(":
            i = find_end(tokens, i)
            continue
        elif token == "{":
            head = tokens[declared:i]
            while head[:1] == ["template"]:
                head = head[find_end(head, 1):]
            brackets = head.index("(") if "(" in head else len(head)
            before = head[:brackets]
            if before[:1] == ["extern"] and len(before) == 2 or not {"namespace", "struct", "class", "union"}.isdisjoint(before) and brackets == len(head):
                declared = i + 1  # What is in it is looked at
            else:
                end = find_end(tokens, i)
                # A function's type among a struct's template arguments looks like one
                if brackets != len(head) and {"=", "struct"}.isdisjoint(before) and re.match(r"[A-Za-z_]", before[-1] if before else ""):
                    found.append((before[-1], head[brackets:] + tokens[i:end]))
                    declared = i = end
                    continue
                i = end
                continue
        i += 1
    return found


def find_aliases(tokens):
    """Of the namespaces, and of the names brought from them"""
    aliases = {}
    for i, token in enumerate(tokens):
        if token not in ("namespace", "using"):
            continue
        statement = tokens[i + 1:tokens.index(";", i)] if ";" in tokens[i:i + 40] else []
        if len(statement) > 2 and statement[1] == "=" and all(re.match(r"\w|::", part) for part in statement[2:]):
            aliases[statement[0]] = tuple(part for part in statement[2:] if part != "::")
        elif token == "using" and "::" in statement and all(re.match(r"\w|::", part) for part in statement):
            names = tuple(part for part in statement if part != "::")
            aliases[names[-1]] = names
    return aliases


def resolve(name, aliases):
    for _ in range(8):
        if name[0] in aliases and aliases[name[0]] != name[:len(aliases[name[0]])]:
            name = aliases[name[0]] + name[1:]
        else:
            break
    return name[1:] if name[0] == "Luma" else name


def read_events(core):
    """The game's events that each function with some of its own runs"""
    text = read(os.path.join(core, "Game", "Vulkan", "VulkanCommandEvents.hpp"))
    kinds = {name: re.findall(r"&Events::(\w+)", bases) for name, bases in re.findall(r"struct (\w+Event)\s*:\s*On<([^{]*)>", text)}
    events = {}
    for name, bases in re.findall(r"struct CommandEvent<&DeviceFunctions::(\w+)>\s*:\s*([^{]*)", text):
        same = re.match(r"CommandEvent<&DeviceFunctions::(\w+)>", bases)
        events[name] = events[same[1]] if same else re.findall(r"&Events::(\w+)", bases) or kinds[re.match(r"\w+", bases)[0]]
    return events


class Code:
    """What the hooks and the handlers of a checkout do in one of the builds"""

    def __init__(self, core, define):
        self.events = read_events(core)
        self.files = preprocess(core, define)
        self.functions, self.aliases, shared = {}, {}, {}
        for file, tokens in self.files.items():
            if file.endswith(".hpp"):
                shared |= find_aliases(tokens)
        for file, tokens in self.files.items():
            self.aliases[file] = shared | find_aliases(tokens)
            for name, body in find_functions(self.drop_unset_events(tokens)):
                self.functions.setdefault(name, []).append((file, body))

    def drop_unset_events(self, tokens):
        """LUMA_EVENT also made the code of an event for the functions that have none, which never runs"""
        kept, i, start = [], 0, ["if", "(", "context", ".", "from_game", "&&", "CommandEvent", "<", "&", "DeviceFunctions", "::"]
        while i < len(tokens):
            if tokens[i] == "if" and tokens[i:i + len(start)] == start and tokens[i + len(start)] not in self.events:
                i = find_end(tokens, find_end(tokens, i + 1))
                continue
            kept.append(tokens[i])
            i += 1
        return kept

    def follow(self, name):
        """What the function gets to, each once in the text's order, and how often it looks a command buffer up"""
        found = []
        for file, body in self.functions.get(name, []):
            self.follow_body(file, body, (name,), found)
        return list(dict.fromkeys(what for what in found if what not in RUNNERS)), found.count(LOOKUP)

    def follow_body(self, file, tokens, path, found):
        aliases, i = self.aliases[file], 0
        while i < len(tokens):
            token = tokens[i]
            if not re.match(r"[A-Za-z_]", token):
                i += 1
                continue
            end = i + 1
            while tokens[end:end + 1] == ["::"] and re.match(r"[A-Za-z_]", tokens[end + 1]):
                end += 2
            name, before, after = tuple(tokens[i:end:2]), tokens[i - 1] if i else "", tokens[end] if end < len(tokens) else ""
            i = end
            if name == ("state",) and after in (".", "->"):
                i = self.follow_state(tokens, end, found)
                continue
            if before in (".", "->"):
                self.follow_member(name[0], tokens, end, found)
                continue
            if before in (".*", "->*"):
                continue
            # The overloads of these that do nothing: for a device's functions, and for the other copies
            if name == ("ResumePass",) and tokens[end + 3:end + 4] == ["device"] or name == ("FollowBufferWrite",) and "ImageToBuffer" not in path[0]:
                continue
            if name[-1] in ("CommandEvent", "RunEvent", "HasEvents") and after == "<":
                function = tokens[tokens.index(">", end) - 1]
                found += [f"event {event}" for event in self.events.get(function, [])]
                i = tokens.index(">", end)
                if name[-1] != "RunEvent":
                    continue
            if len(name) > 1 and name[-2] in ("DeviceFunctions", "SplitFunctions"):
                found.append(f"driver {name[-1]}")
                continue
            if name[-1].startswith("VK_DYNAMIC_STATE_") or len(name) > 1 and name[-2] == "VkStencilOpState":
                found.append(name[-1])
                continue
            full = resolve(name, aliases)
            if full[0] in FEATURES:
                if full[-1].startswith("on_"):
                    found.append(f"event {full[-1]}")
                elif len(full) > 1 and full[-2] in ("Counter", "MemoryCall") or self.is_call(tokens, end):
                    found.append("::".join(full))
                continue
            if full[-1].startswith("Detour") and len(full[-1]) > len("Detour") and full[-1] in self.functions:
                found.append(f"detour {full[-1]}")  # Looked at by itself
                continue
            if full[-1] in self.functions and full[-1] not in path and (after in ("(", "<", ",", ")") or before == "&") and before not in ("struct", "class"):
                for other, body in self.find_bodies(full, file):
                    self.follow_body(other, body, (*path, full[-1]), found)

    def find_bodies(self, name, file):
        """The file's own functions of the name, else those of its side: a hook and a handler can have the same"""
        bodies = self.functions[name[-1]]
        own = [(other, body) for other, body in bodies if other == file]
        is_handler = "Handlers" in name or "Handlers" in file
        return own or [(other, body) for other, body in bodies if ("Handlers" in other) == is_handler] or bodies

    @staticmethod
    def is_call(tokens, i):
        """A call, or the declaration of an object that is made with arguments"""
        if tokens[i] == "<":
            i = find_end(tokens, i)
        return tokens[i] == "(" or re.match(r"[a-z]", tokens[i]) is not None and tokens[i + 1] == "("

    @staticmethod
    def follow_state(tokens, end, found):
        """What it sets or reads of a command buffer's state"""
        chain = []
        while tokens[end] in (".", "->") and re.match(r"[a-z]", tokens[end + 1]) and tokens[end + 1] not in STANDARD:
            chain.append(tokens[end + 1])
            end += 2
        found.append("state " + ".".join(chain))
        return end

    @staticmethod
    def follow_member(name, tokens, end, found):
        owner = tokens[end - 3] if end >= 3 else ""
        if name.startswith("on_"):
            found.append(f"event {name}")
        elif name in LUMA_OBJECTS:
            found.append(f"objects {name}")
        elif owner in ("functions", "driver", "others"):
            found.append(f"driver {name}")
        elif tokens[end] == "(" or tokens[end:end + 2] == ["<", "&"]:
            if name[0].isupper():
                found.append(f".{name}")  # Of one of Luma's objects
            elif name not in STANDARD and owner == "dispatch":
                found.append(f"driver {name}")


def read_table(core, name):
    text = read(os.path.join(core, "Hooks", "Vulkan", "VulkanFunctions.hpp"))
    table = re.search(rf"#define {name}\(X\)((?:.*\\\n)*.*)", text)[1]
    return ["/".join(re.split(r",\s*", entry)) for entry in re.findall(r"X\(([^)]*)\)", table)]


def describe(core):
    """What the baseline has"""
    with ThreadPoolExecutor() as pool:
        codes = dict(zip(BUILDS, pool.map(lambda define: Code(core, define), BUILDS.values())))
    hooks = read(os.path.join(core, "Hooks", "Vulkan", "VulkanHooks.cpp"))
    code = codes["Development"]
    detours = sorted({name for name in code.functions if name.startswith("Detour") and name != "Detour"})
    described = {"hooked": read_table(core, "LUMA_VULKAN_HOOKED_FUNCTIONS"), "split": read_table(core, "LUMA_VULKAN_SPLIT_FUNCTIONS"),
                 "exports": sorted(set(re.findall(r'xportHook\w*(?:<[^>]*>)?\([^"\n]*"(\w+)"', hooks))),
                 "detours": detours}
    for build, code in codes.items():
        described[build] = {name: code.follow(name) for name in (*detours, *ENTRIES)}
    return described, codes


def get_group(file):
    return next((group for group, starts in GROUPS.items() if any(file.startswith(start) for start in starts)), None)


def find_known_features(core, codes):
    """By hook file: how often it names each feature, and what it includes of them"""
    known = {}
    for path in list_sources(core):
        file = os.path.basename(path)
        if os.path.basename(os.path.dirname(os.path.dirname(path))) != "Hooks":
            continue
        counts = {}
        for code in codes.values():
            tokens, found, i = code.files[file], {}, 0
            aliases = code.aliases[file]
            declares = False
            while i < len(tokens):
                end = i + 1
                while tokens[end:end + 1] == ["::"]:
                    end += 2
                if tokens[i] in ("namespace", ";", "}"):
                    declares = tokens[i] == "namespace"
                elif re.match(r"[A-Z]", tokens[i]) and not declares and (i == 0 or tokens[i - 1] not in ("::", ".", "->")):
                    full = resolve(tuple(tokens[i:end:2]), aliases)
                    if full[0] in FEATURES and len(full) > 1:
                        found[full[0]] = found.get(full[0], 0) + 1
                elif tokens[i] == "{":
                    declares = False
                i = end
            counts = {name: max(counts.get(name, 0), found.get(name, 0)) for name in counts | found}
        includes = [name for name in re.findall(r'^\s*#\s*include "([^"]+)"', read(path), re.MULTILINE) if name.split("/")[0] in FEATURES and name not in SIGNATURE_HEADERS]
        if file in LAYERS:
            feature, header = LAYERS[file]
            counts.pop(feature, None)
            includes = [name for name in includes if name != header]
        if (file != "VulkanDispatch.hpp" and counts) or includes:  # It has pointers to each feature's state
            known[file] = counts, includes
    return known


def main():
    arguments = [argument for argument in sys.argv[1:] if not argument.startswith("--")]
    done = set(GROUPS) if "all" in arguments else {argument.upper() for argument in arguments}
    if done - set(GROUPS):
        sys.exit(f"No such group: {', '.join(sorted(done - set(GROUPS)))}")
    core = next((argument.split("=", 1)[1] for argument in sys.argv if argument.startswith("--core=")), CORE)
    now, codes = describe(core)
    if "--record" in sys.argv:
        now["Publishing"] = {name: what for name, what in now["Publishing"].items() if what != now["Development"][name]}
        with open(BASELINE, "w", encoding="utf-8", newline="\r\n") as file:
            lines = [f'"{key}": {json.dumps(value)}' if isinstance(value, list) else f'"{key}": {{\n' + ",\n".join(f'  "{name}": {json.dumps(what)}' for name, what in value.items()) + "\n}"
                     for key, value in now.items()]
            file.write("{\n" + ",\n".join(lines) + "\n}\n")
        print(f"Recorded {len(now['detours'])} detours")
        return
    before = json.loads(read(BASELINE))
    before["Publishing"] = before["Development"] | before["Publishing"]
    errors = []
    for key in ("hooked", "split", "exports", "detours"):
        errors += [f"{key}: {name} is gone" for name in sorted(set(before[key]) - set(now[key]))] + [f"{key}: {name} is new" for name in sorted(set(now[key]) - set(before[key]))]
    for name in now["detours"]:
        defined = [file for file, _ in codes["Development"].functions[name] if file.endswith(".cpp")]
        if len(defined) != 1:
            errors.append(f"{name} is defined {len(defined)} times: {', '.join(defined)}")
    others = 0
    for build in BUILDS:
        for name, (old, old_lookups) in before[build].items():
            new, lookups = now[build].get(name, ([], 0))
            lost, added = sorted(set(old) - set(new)), sorted(set(new) - set(old))
            if lost:
                errors.append(f"{build}, {name} lost: {', '.join(lost)}")
            if added:
                errors.append(f"{build}, {name} has: {', '.join(added)}")
            if lookups > old_lookups:
                errors.append(f"{build}, {name} looks the command buffer up {lookups} times, not {old_lookups}")
            old, new = ([what for what in calls if not what.startswith("driver")] for calls in (old, new))
            if old != new and not lost and not added:
                others += 1
                if "--order" in sys.argv:
                    print(f"{build}, {name} in another order:\n  before: {', '.join(old)}\n  now:    {', '.join(new)}")
    if others:
        print(f"{others} in another order, by the text{'' if '--order' in sys.argv else ' (--order shows them)'}")
    known = find_known_features(core, codes)
    for file, (counts, includes) in known.items():
        group = get_group(file)
        text = f"{file}{f' ({group})' if group else ''} knows the features: " + ", ".join(f"{name} {count}" for name, count in sorted(counts.items())) + f"; {len(includes)} of their headers"
        if group in done or done == set(GROUPS):
            errors.append(text)
        else:
            print(text)
    for error in errors:
        print(f"ERROR: {error}")
    print(f"{len(errors)} errors" if errors else f"All {len(now['detours'])} detours do what they did" + (f", {len(known)} hook files know the features" if known else ", no hook file knows a feature"))
    sys.exit(min(len(errors), 100))


if __name__ == "__main__":
    main()
