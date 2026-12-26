"""Whether each step of a Vulkan detour is still on its side of the driver's call, and the caller is asked for in the detour itself

Usage: Sides.py [--core=<another checkout's Luma2/Source/Core>] [--record] [--unknown]
--record: writes Sides.json from the sources of --core, as Check.py's does with Baseline.json. Not while the logic moves.
--unknown: names the detours that can't be compared.

What Check.py leaves out: it compares the steps without the driver among them. A handle is another object's as soon as the driver has freed it, on any thread, so what
forgets it has to come before. It's by the text: a call that is made again counts by its first time. A few seconds, no GPU.
"""
import json
import os
import re
import sys

import Check

RECORD = os.path.join(os.path.dirname(os.path.abspath(__file__)), "Sides.json")
TEMPLATES = {"HandleBefore", "HandleAfter", "PassToHandler"}
NO_CALLS = {"RunEvent", "CommandEvent"}  # They only name the function, for its events
TIMER = ("Trace::Stats::Vulkan::TimeMemoryCall", "Trace::Stats::Vulkan::MemoryCall::")  # Around the driver's call
IN_LAMBDA = {"Trace::Vulkan::HandleCall", "Game::DrawEvents::Vulkan::Run"}  # A draw's driver call is written ahead of all that runs it
# The calls that aren't the game's go to the driver ahead of everything
OTHERS_CALLS = (["if", "(", "!", "context", ".", "from_game", ")", "return"], ["if", "(", "Scope", "::", "IsActive", "(", ")", ")", "return"])


def place_driver(tokens):
    """The driver's call where a template makes it: its function is named ahead of what the template does"""
    placed, i = [], 0
    while i < len(tokens):
        if any(tokens[i:i + len(start)] == start for start in OTHERS_CALLS):
            i = tokens.index(";", i) + 1
            continue
        if tokens[i:i + 2] == ["functions", "."] and tokens[i - 1] not in (".", "->"):
            i += 3  # A replay's, which is another command buffer's or a later call
            continue
        if tokens[i + 1:i + 5] != ["<", "&", "DeviceFunctions", "::"]:
            placed.append(tokens[i])
            i += 1
            continue
        token, call, end = tokens[i], ["functions", ".", tokens[i + 5], "(", ")"], Check.find_end(tokens, i + 1)
        if token in TEMPLATES:
            handler = [*tokens[i + 7:end - 1], ","]
            placed += {"HandleBefore": handler + call, "HandleAfter": call + handler, "PassToHandler": handler}[token]
        elif token in NO_CALLS or tokens[end] != "(":
            placed += tokens[i:end]
        elif token == "KeepState":
            placed.append(token)
        else:
            last = Check.find_end(tokens, end)
            placed += [token, *place_driver(tokens[end:last]), *call]
            end = last
        i = end
    return placed


class Code(Check.Code):
    def __init__(self, core, define):
        super().__init__(core, define)
        for bodies in self.functions.values():
            bodies[:] = [(file, place_driver(body)) for file, body in bodies]

    def split(self, name):
        """What comes before the driver's call, and from there on. None when the text doesn't tell: a function of several detours can make it."""
        steps = []
        for file, body in self.functions.get(name, []):
            self.follow_body(file, body, (name,), steps)
        call = "driver " + name.removeprefix("Detour")
        if call not in steps or not IN_LAMBDA.isdisjoint(steps):
            return None
        place = steps.index(call)
        return [sorted({step for step in part if not step.startswith(("driver", *TIMER)) and step not in Check.RUNNERS}) for part in (steps[:place], steps[place:])]


def check_callers(code):
    """The return address is the game's in the detour itself, and VulkanExportHooks.hpp has another for the ones it knows"""
    errors, asking = [], set()
    for name, bodies in code.functions.items():
        for file, body in bodies:
            if "_ReturnAddress" not in body:
                continue
            if "Handlers" in file:
                errors.append(f"{name} of {file} asks for its own caller")
            if "GetExportCaller" in body:
                asking.add(name)
                if not name.startswith("Detour"):
                    errors.append(f"{name} of {file} gets the caller of a detour from its own")
    tokens = " ".join(token for body in code.files.values() for token in body)
    known = set(re.findall(r"NEEDS_CALLER < & (\w+) > = true", tokens))
    return errors + [f"{name} asks for the caller, but an export doesn't tell it" for name in sorted(asking - known)] + [f"{name} doesn't ask for its caller" for name in sorted(known - asking)]


def main():
    core = next((argument.split("=", 1)[1] for argument in sys.argv if argument.startswith("--core=")), Check.CORE)
    codes = {build: Code(core, define) for build, define in Check.BUILDS.items()}
    detours = json.loads(Check.read(Check.BASELINE))["detours"]
    now = {build: {name: code.split(name) for name in detours} for build, code in codes.items()}
    if "--record" in sys.argv:
        with open(RECORD, "w", encoding="utf-8", newline="\r\n") as file:
            builds = [f'"{build}": {{\n' + ",\n".join(f'  "{name}": {json.dumps(sides)}' for name, sides in found.items()) + "\n}" for build, found in now.items()]
            file.write("{\n" + ",\n".join(builds) + "\n}\n")
        print(f"Recorded {len(detours)} detours")
        return
    before = json.loads(Check.read(RECORD))
    errors, unknown = [], set()
    for build, code in codes.items():
        errors += [f"{build}, {error}" for error in check_callers(code)]
        for name in detours:
            old, new = before[build][name], now[build][name]
            if not old or not new:
                unknown.add(name)
                if old:
                    errors.append(f"{build}, {name}: the driver's call isn't found any more")
                continue
            for old_side, new_side, text in zip(old, new, ("before", "after")):
                if added := sorted(set(new_side) - set(old_side)):
                    errors.append(f"{build}, {name} now has {text} the driver: {', '.join(added)}")
                if lost := sorted(set(old_side) - set(new_side)):
                    errors.append(f"{build}, {name} no longer has {text} the driver: {', '.join(lost)}")
    for error in errors:
        print(f"ERROR: {error}")
    print(f"{len(errors) or 'No'} errors, {len(detours) - len(unknown)} detours compared, {len(unknown)} where the text doesn't tell")
    if "--unknown" in sys.argv:
        print(", ".join(sorted(unknown)))
    sys.exit(min(len(errors), 100))


if __name__ == "__main__":
    main()
