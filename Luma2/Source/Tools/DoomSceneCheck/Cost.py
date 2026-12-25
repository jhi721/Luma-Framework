"""DOOM (2016): the GPU's time for the scene in 16 bit float at 3840x2160, and Luma's motion blur against the game's on a GPU. No game.

    python Cost.py <Check.py's folder> [nvidia | amd]

Under the lock of the GPU tests (GpuLock.py). VULKAN_SDK: for dxc. Needs Visual Studio."""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if "LUMA_GPU_LOCK" not in os.environ:
        lock = os.path.join(HERE, "..", "VulkanCaptureTest", "GpuLock.py")
        return subprocess.run([sys.executable, lock, sys.executable, *sys.argv]).returncode
    import Check
    import Native
    folder, gpu = os.path.abspath(sys.argv[1]), sys.argv[2] if len(sys.argv) > 2 else "nvidia"
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as output:
        shaders = Check.compile_all(folder, output)
        for name in shaders:
            source = os.path.join(output, name + "0")
            if os.path.exists(source):
                shutil.copy2(source, os.path.join(output, name + ".spv"))
        for _, pixel, _ in Check.QUALITIES.values():
            shutil.copy2(os.path.join(folder, pixel + ".spv"), output)
        for name, stage, file in (("Copy_VS", "vs", "Luma_Copy_VS.vs_5_0.hlsl"), ("Copy_PS", "ps", "Luma_Copy_PS.hlsl")):
            subprocess.run([os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe"), "-T", stage + "_6_0", "-E", "main", "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-D", "_VULKAN=1", "-I", Check.CORE,
                            os.path.join(Check.CORE, "Core", file), "-Fo", os.path.join(output, name + ".spv")], check=True)
        os.chdir(output)
        failed, printed = Native.run(output, [os.path.join(HERE, "CostTest.cpp")], gpu)
        os.chdir(HERE)
    print(printed, end="")
    return 1 if failed or Check.Tone.failures else 0


if __name__ == "__main__":
    sys.exit(main())
