"""Runs a command that uses a gpu, one at a time on this PC: GpuLock.py <command> [arguments]. The test apps refuse to start without it (GpuLock.hpp).

%TEMP%\\LumaGpuTests.lock is held meanwhile, and waited for. While %TEMP%\\LumaGpuTests.off exists nothing runs. Exit code: the command's, 99 when it wasn't run.
What the command started ends with this process, however that ends: nothing of it is left on the gpu once the lock is free.
"""
import ctypes
import msvcrt
import os
import subprocess
import sys
import time

TEMP = os.environ["TEMP"]
OFF = os.path.join(TEMP, "LumaGpuTests.off")
WAIT = 600
CREATE_SUSPENDED = 4


def make_job():
    """Windows ends the processes in it with its last handle, this process's"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateJobObjectW.restype = ctypes.c_void_p
    job = ctypes.c_void_p(kernel32.CreateJobObjectW(None, None))
    limits = (ctypes.c_uint64 * 18)()  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
    limits[2] = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not job or not kernel32.SetInformationJobObject(job, 9, limits, ctypes.sizeof(limits)):
        raise ctypes.WinError(ctypes.get_last_error())
    return kernel32, job


def run(command):
    kernel32, job = make_job()
    process = subprocess.Popen(command, env=dict(os.environ, LUMA_GPU_LOCK=str(os.getpid())), creationflags=CREATE_SUSPENDED)
    handle = ctypes.c_void_p(int(process._handle))
    if not kernel32.AssignProcessToJobObject(job, handle):
        error = ctypes.WinError(ctypes.get_last_error())
        process.kill()
        raise error
    ctypes.WinDLL("ntdll").NtResumeProcess(handle)  # subprocess doesn't keep the thread's handle
    return process.wait()


if len(sys.argv) < 2:
    sys.exit(__doc__)
with open(os.path.join(TEMP, "LumaGpuTests.lock"), "a") as lock:
    deadline = time.time() + WAIT
    while True:
        if os.path.exists(OFF):
            print(f"GPU tests are off: {OFF}")
            sys.exit(99)
        try:
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            break
        except OSError:
            if time.time() > deadline:
                print("Another GPU test didn't end")
                sys.exit(99)
            time.sleep(0.2)
    # Windows releases it when this process ends, however it does
    sys.exit(run(sys.argv[1:]))
