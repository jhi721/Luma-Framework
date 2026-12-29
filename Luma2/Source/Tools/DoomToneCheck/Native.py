"""Builds a C++ check of a game's headers with Visual Studio, warnings as failures, and runs it"""
import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
LUMA2 = os.path.abspath(os.path.join(HERE, "..", "..", ".."))


def run(output, sources, *arguments, game="DOOM 2016"):
    """The first source names the executable. Returns its exit code (None if it doesn't build) and what was printed."""
    vswhere = os.path.join(os.environ["ProgramFiles(x86)"], "Microsoft Visual Studio", "Installer", "vswhere.exe")
    studio = subprocess.run([vswhere, "-latest", "-products", "*", "-property", "installationPath"], capture_output=True, text=True, check=True).stdout.strip()
    source, external = os.path.join(LUMA2, "Source"), os.path.join(LUMA2, "External")
    resources, core = (os.path.join(LUMA2, "Resources", name, "Shaders") for name in (game, "Global"))
    includes = [os.path.join(source, "Core"), os.path.join(source, "Games", game), resources, core, os.path.join(LUMA2, "..", "Source", "Shared"), external, os.path.join(external, "Vulkan"), os.path.join(LUMA2, "..", "Source", "External", "WDK", "includes")]
    name = os.path.splitext(os.path.basename(sources[0]))[0]
    executable, script = os.path.join(output, name + ".exe"), os.path.join(output, name + ".cmd")
    with open(script, "w") as file:
        file.write(f'@call "{studio}\\VC\\Auxiliary\\Build\\vcvarsall.bat" x64 >nul 2>&1\n@cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /WX /Zc:preprocessor /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DDEVELOPMENT=1 /DTEST=0 '
                   + "/external:anglebrackets /external:W0 " + " ".join(f'/I "{path}"' for path in includes) + " " + " ".join(f'"{path}"' for path in sources) + f' /Fe:"{executable}"\n')
    build = subprocess.run(["cmd", "/c", script], capture_output=True, text=True, cwd=output)
    if build.returncode != 0:
        return None, build.stdout[-2000:] + build.stderr[-500:]
    ran = subprocess.run([executable, *arguments], capture_output=True, text=True)
    return ran.returncode, ran.stdout
