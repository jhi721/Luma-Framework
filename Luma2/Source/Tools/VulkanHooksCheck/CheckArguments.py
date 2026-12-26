"""Whether the arguments of the Vulkan hooks keep their order on the way to the driver, which Check.py doesn't see and the compiler only does between types (see Run.cmd)

Usage: CheckArguments.py [--core=<another checkout's Luma2/Source/Core>]

Each detour gives its parameters to the handler of its own function. What a detour or a handler gives the driver, an event or the kept state in the place of
a parameter is that one or something else it made, but not another parameter.
"""
import re
import sys

from Check import BUILDS, CORE, Code, find_end

BODIES = ("PassToHandler", "HandleBefore", "HandleAfter")
WRAPPERS = {"RunEvent": 0, "RunCall": 0, "KeepState": 1}  # Of the function's arguments: without the command buffer for the last


def split(tokens):
    """At the commas outside of brackets"""
    parts, depth = [[]], 0
    for token in tokens:
        depth += token in ("(", "{", "[")
        depth -= token in (")", "}", "]")
        if token == "," and not depth:
            parts.append([])
        else:
            parts[-1].append(token)
    return [part for part in parts if part]


def get_parameters(body):
    """The names, None for an unnamed one, and the body without them"""
    end = find_end(body, 0)
    parameters = [part[:part.index("[")] if "[" in part else part for part in split(body[1:end - 1])]
    return [part[-1] if len(part) > 1 and re.match(r"[a-z]\w*$", part[-1]) and not part[-1].endswith("_t") else None for part in parameters], body[end:]


def find_calls(function, body):
    """(what is called, its arguments, how many parameters it leaves out) where the function's go"""
    for i, token in enumerate(body):
        if token == function and body[i - 2:i] == ["functions", "."] and body[i + 1:i + 2] == ["("]:
            yield "the driver", split(body[i + 2:find_end(body, i + 1) - 1]), 0
        elif token in WRAPPERS and body[i + 1:i + 6] == ["<", "&", "DeviceFunctions", "::", function]:
            start = body.index("(", i)
            yield token, split(body[start + 1:find_end(body, start) - 1]), WRAPPERS[token]


def check_order(where, function, names, body, errors):
    for callee, arguments, skipped in find_calls(function, body):
        expected = names[skipped:]
        given = arguments[len(arguments) - len(expected):]
        if len(given) != len(expected):
            errors.append(f"{where} gives {callee} {len(arguments)} arguments, not {len(expected)}")
            continue
        for argument, name in zip(given, expected):
            if len(argument) == 1 and argument[0] != name and argument[0] in names:
                errors.append(f"{where} gives {callee} {argument[0]} as {name}")


def check(code):
    errors, moved = [], 0
    detours = {name[len("Detour"):]: name for name in code.functions if name.startswith("Detour") and name != "Detour"}
    for function, detour in detours.items():
        for file, tokens in code.functions[detour]:
            if not file.endswith(".cpp"):
                continue
            names, body = get_parameters(tokens)
            check_order(detour, function, names, body, errors)
            start = next((i for i, token in enumerate(body) if token in BODIES), None)
            if start is None:
                continue
            moved += 1
            end = find_end(body, start + 1)
            used, handler = (part[-1] for part in split(body[start + 2:end - 1]))
            given = [" ".join(argument) for argument in split(body[end + 1:find_end(body, end) - 1])]
            if used != function or handler not in (function, f"Pre{function}", f"Post{function}"):
                errors.append(f"{detour} calls {used} and {handler}")
            if given != names:
                errors.append(f"{detour} gives {', '.join(given)}, not {', '.join(map(str, names))}")
            handlers = [(other, body) for other, body in code.functions.get(handler, []) if "Handlers" in other]
            if len(handlers) != 1:
                errors.append(f"{handler} is defined {len(handlers)} times in the handlers")
            for _, tokens in handlers:
                taken, body = get_parameters(tokens)
                if len(taken) != len(names) + 1 or any(name not in (None, own) for name, own in zip(taken[1:], names)):
                    errors.append(f"{handler} takes {', '.join(map(str, taken[1:]))}, not {', '.join(map(str, names))}")
                    continue
                check_order(handler, function, taken[1:], body, errors)
    return errors, len(detours), moved


def main():
    core = next((argument.split("=", 1)[1] for argument in sys.argv if argument.startswith("--core=")), CORE)
    failed = 0
    for build, define in BUILDS.items():
        errors, detours, moved = check(Code(core, define))
        for error in errors:
            print(f"ERROR: {build}, {error}")
        failed += len(errors)
        print(f"{build}: {detours} detours, {moved} of them with a handler, {len(errors)} errors")
    sys.exit(min(failed, 100))


if __name__ == "__main__":
    main()
