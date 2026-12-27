"""The exports of Luma as the game's vulkan-1.dll (see Run.cmd)"""
import hashlib
import os
import re
import struct
import sys

SOURCE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(SOURCE), "VulkanCaptureTest"))
import SourceTest
from Builds import CORE, LUMA2, Program, get_out, run_tool

NAME = "LumaVulkanExportsTest"
DEFINITION = os.path.join(CORE, "System", "Vulkan", "VulkanExports.def")
OWN = ("vkCreateDevice", "vkCreateInstance", "vkGetDeviceProcAddr", "vkGetInstanceProcAddr")  # Luma's functions
MISSING = "vkUnmapMemory2"  # The fakes don't have it
WITH_ARGUMENTS = ("vkCmdPipelineBarrier", "vkCmdSetDepthBias", "vkCmdSetLineWidth", "vkGetBufferDeviceAddress")  # In FakeVulkan.cpp
COUNT, DIGEST = 265, "77d1a245"  # Of the sorted names. Another Vulkan version changes them


def read_exports(path):
    """name: what it forwards to, or the first two bytes of its code"""
    with open(path, "rb") as file:
        data = file.read()
    header = struct.unpack_from("<I", data, 0x3C)[0]
    sections, optional = struct.unpack_from("<H", data, header + 6)[0], header + 24
    size = struct.unpack_from("<H", data, header + 20)[0]
    start, length = struct.unpack_from("<II", data, optional + (112 if struct.unpack_from("<H", data, optional)[0] == 0x20B else 96))

    def locate(address):
        for section in range(sections):
            virtual_size, virtual, raw_size, raw = struct.unpack_from("<IIII", data, optional + size + 40 * section + 8)
            if virtual <= address < virtual + max(virtual_size, raw_size):
                return address - virtual + raw
        raise ValueError(hex(address))

    def read_text(address):
        at = locate(address)
        return data[at:data.index(b"\0", at)].decode()

    count, functions, names, ordinals = struct.unpack_from("<IIII", data, locate(start) + 24)
    exports = {}
    for index in range(count):
        ordinal = struct.unpack_from("<H", data, locate(ordinals) + 2 * index)[0]
        function = struct.unpack_from("<I", data, locate(functions) + 4 * ordinal)[0]
        exports[read_text(struct.unpack_from("<I", data, locate(names) + 4 * index)[0])] = read_text(function) if start <= function < start + length else data[locate(function):][:2]
    return exports


def check_exports(path):
    # A built one also has those of Luma as a Vulkan layer, and VulkanDrawTest's
    exports = {name: target for name, target in read_exports(path).items() if "Luma" not in name and name != "vkNegotiateLoaderLayerInterfaceVersion"}
    digest = hashlib.sha1("\n".join(sorted(exports)).encode()).hexdigest()[:8]
    failures = [f"{name} forwards to {target}" for name, target in exports.items() if isinstance(target, str)]
    # jmp [address]: a call would make Luma the caller
    failures += [f"{name} isn't a jump" for name, target in exports.items() if name not in OWN and isinstance(target, bytes) and target != b"\xFF\x25"]
    if (len(exports), digest) != (COUNT, DIGEST):
        failures.append(f"{len(exports)} exports with the digest {digest}, not {COUNT} with {DIGEST}")
    print("\n".join(f"FAILED {path}: {failure}" for failure in failures) or f"  ok   {path}: {len(exports)} exports, no forwarder, {len(exports) - len(OWN)} are a jump")
    return not failures


def write(path, text):
    with open(path, "w") as file:
        file.write(text)


with open(DEFINITION) as file:
    definition = file.read()
stubs = re.findall(r"^   (\w+)$", definition, re.MULTILINE)
out = get_out(NAME)
stub_library = f"Stubs-{hashlib.sha1(definition.encode()).hexdigest()[:8]}.lib"  # A program's stamp has the name, not the contents
for platform in SourceTest.PLATFORMS:
    folder = os.path.join(out, platform)
    for system in ("System", "Forwarding", "Damaged"):
        os.makedirs(os.path.join(folder, system), exist_ok=True)
    write(os.path.join(folder, "Damaged", "vulkan-1.dll"), "not a dll")
    if not os.path.exists(os.path.join(folder, stub_library)):
        part = f"{stub_library[:-4]}.{os.getpid()}"
        run_tool(platform, ["lib", "/nologo", "/def:" + DEFINITION, "/name:vulkan-1.dll", "/machine:" + platform, f"/out:{part}.lib"], folder)
        os.remove(os.path.join(folder, part + ".exp"))
        os.replace(os.path.join(folder, part + ".lib"), os.path.join(folder, stub_library))
write(os.path.join(out, "Names.hpp"), "".join(f"X({name})\n" for name in stubs if name not in (MISSING, *WITH_ARGUMENTS)))
# As Wine's: its exports forward to a dll that it doesn't import, there winevulkan.dll
write(os.path.join(out, "ForwardingVulkan.cpp"), "".join(f'#pragma comment(linker, "/EXPORT:{name}=FakeWineVulkan.{name}")\n' for name in (*OWN, *stubs) if name != MISSING))


def in_source(file):
    return os.path.join(SOURCE, file)


OPTIONS = ("/O2", "/Zc:preprocessor", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/I", CORE, "/I", out, "/DDEVELOPMENT=0", "/DTEST=0")
LUMA = (in_source("LumaDll.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in ("System/Vulkan/VulkanExports", "System/Modules", "Utils/Strings")))
FAKE = (in_source("FakeVulkan.cpp"),)
PROGRAMS = [Program("vulkan-1.dll", LUMA, (*OPTIONS, "/LD", "/DGetSystemDirectoryW=GetTestDirectoryW", "/DLoadLibraryW=LoadTestLibraryW"), (stub_library, "delayimp.lib", "version.lib", "/DEF:" + DEFINITION, "/DELAYLOAD:vulkan-1.dll", "/DELAYLOAD:version.dll")),
            Program(os.path.join("System", "vulkan-1.dll"), FAKE, (*OPTIONS, "/LD")),
            Program(os.path.join("Forwarding", "vulkan-1.dll"), (os.path.join(out, "ForwardingVulkan.cpp"),), (*OPTIONS, "/LD")),
            Program("FakeWineVulkan.dll", FAKE, (*OPTIONS, "/LD", "/DWINE")),  # The define only gives it an object of its own: two of one name would be written at once
            Program("ImportingGame.exe", (in_source("ImportingGame.cpp"),), OPTIONS, (stub_library,)),
            Program("VulkanExportsTest.exe", (in_source("VulkanExportsTest.cpp"),), OPTIONS)]
RUNS = [(what, "VulkanExportsTest.exe", folder, mode) for what, folder, mode in (
    ("the calls", "System", "calls"), ("first calls of many threads", "System", "threads"), ("the calls, with OptiScaler's hook of LoadLibrary", "System", "hooked"), ("the calls, with Wine's forwarders", "Forwarding", "calls"), ("first calls of many threads, with Wine's forwarders", "Forwarding", "threads"), ("no Vulkan", "Nowhere", "nothing"),
    ("a system's dll that can't be read", "Damaged", "damaged"), ("Luma in the place of the system's dll", ".", "itself"))]

failed = SourceTest.run_tests(NAME, PROGRAMS, RUNS)
for library in (*(os.path.join(out, platform, "vulkan-1.dll") for platform in SourceTest.PLATFORMS), *sys.argv[1:]):
    failed += not check_exports(library)
print(f"{failed} failed" if failed else "All passed, the exports too")
sys.exit(failed)
