"""Luma's frame generation on Vulkan with fakes of the driver and AMD's library (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program
from SourceTest import X64, main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/Zc:preprocessor", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"),
           "/external:I", os.path.join(LUMA2, "External", "Streamline", "include"), "/external:I", EXTERNAL, "/external:I", os.path.join(EXTERNAL, "FidelityFX", "FG", "Kits", "FidelityFX"),
           "/I", SHARED, "/I", CORE, "/I", SHADERS, "/FIPch.hpp")


def in_source(*files):
    return [os.path.join(SOURCE, file) for file in files]


def in_core(*sources):
    return [os.path.join(CORE, *source.split("/")) + ".cpp" for source in sources]


DEVICE_SOURCES = in_core("Display/Vulkan/VulkanSwapchain", "Display/Vulkan/VulkanMirror", "Display/Vulkan/VulkanPresentSemaphores", "Display/Vulkan/VulkanQueueTransfer",
                         "Handlers/Vulkan/VulkanLateSwapchains", "Hooks/Vulkan/VulkanQueues", "Trace/Vulkan/VulkanMemoryStats")
# Of the database and the allocators, what needs the game's shaders and commands isn't linked: the test never gets there
FRAMES_SOURCES = in_core("DeviceData/DeviceData", "Effects/FrameGeneration/D3D11/D3D11FrameGeneration", "Effects/FrameGeneration/D3D12/D3D12FrameGeneration", "Effects/FrameGeneration/FrameGeneration",
                         "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration", "Effects/FrameGeneration/Vulkan/VulkanFrameStarts", "Effects/LowLatency/FramePacer", "Effects/LowLatency/GameFrames", "Hooks/D3D12/D3D12Lifetime", "Hooks/ObjectLifetime", "Hooks/Vulkan/VulkanQueues", "Resources/D3D11/D3D11ResourceAllocator",
                         "Resources/D3D11/D3D11ResourceDatabase", "Resources/D3D12/D3D12ResourceAllocator", "Resources/D3D12/D3D12ResourceDatabase", "Resources/ResourceAllocator", "Resources/ResourceDatabase",
                         "Resources/Vulkan/VulkanResourceDatabase", "Utils/DXGI/DXGIFormat", "Utils/Vulkan/VulkanFormat")
FRAMES_OPTIONS = ("/bigobj", "/external:I", os.path.join(LUMA2, "External", "DirectXTex"), "/external:I", os.path.join(LUMA2, "External", "glaze", "include"),
                  "/external:I", os.path.join(LUMA2, "External", "imgui"), "/external:I", os.path.join(EXTERNAL, "WDK", "includes"), "/external:I", os.path.join(EXTERNAL, "safetyhook", "include"),
                  "/external:I", os.path.join(EXTERNAL, "zydis", "include"), "/external:I", os.path.join(EXTERNAL, "zydis", "dependencies", "zycore", "include"),
                  "/external:I", os.path.join(EXTERNAL, "XeSS", "inc"), "/external:anglebrackets", "/DTEST=0")
FRAMES_LIBRARIES = ("d3d11.lib", "d3d12.lib", "dxgi.lib", "dxguid.lib", "user32.lib", "/FORCE:UNRESOLVED", "/IGNORE:4006,4088")
SWAPCHAIN_SOURCES = (*in_source("SwapchainTest.cpp"), *in_core("Effects/LowLatency/GameFrames", "Effects/LowLatency/FramePacer", "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration", "Effects/FrameGeneration/Vulkan/VulkanFrameStarts", "Effects/FrameGeneration/FrameGeneration", "Effects/SMAA/Smaa", "Hooks/Vulkan/VulkanQueues"))
PROGRAMS = [Program("SwapchainTest.exe", SWAPCHAIN_SOURCES, (*OPTIONS, "/DLUMA_USE_XESS_FG=1", "/DLUMA_USE_FSR_FG=1")),
            Program("SwapchainBridgeTest.exe", SWAPCHAIN_SOURCES, (*OPTIONS, "/DLUMA_USE_FG_BRIDGE=1")),
            Program("vulkan-1.dll", tuple(in_source("FakeVulkan.cpp")), (*OPTIONS, "/LD")),
            Program("amd_fidelityfx_framegeneration_vk.dll", tuple(in_source("FakeFfx.cpp", "FakeFfx.rc")), (*OPTIONS, "/LD"), ("vulkan-1.lib",)),
            Program("ProvidersTest.exe", (*in_source("ProvidersTest.cpp"), *in_core("Effects/FrameGeneration/Vulkan/VulkanDlssG", "Effects/FrameGeneration/Vulkan/VulkanFfxFg", "Effects/FrameGeneration/DlssG",
                                          "Effects/FrameGeneration/Ffx", "Hooks/Vulkan/VulkanQueues")),
                    (*OPTIONS, "/DLUMA_USE_STREAMLINE=1", "/DLUMA_USE_FSR_FG=1", "/DDEVELOPMENT=1"), ("user32.lib",)),
            Program("FramesTest.exe", (*in_source("FramesTest.cpp"), *FRAMES_SOURCES), (*OPTIONS, *FRAMES_OPTIONS, "/DDEVELOPMENT=0"), FRAMES_LIBRARIES),
            Program("PacingTest.exe", (*in_source("FramesTest.cpp"), *FRAMES_SOURCES), (*OPTIONS, *FRAMES_OPTIONS, "/DTEST_PACING=1", "/DDEVELOPMENT=1"), FRAMES_LIBRARIES),
            Program("PacingPublishingTest.exe", (*in_source("FramesTest.cpp"), *FRAMES_SOURCES), (*OPTIONS, *FRAMES_OPTIONS, "/DTEST_PACING=1", "/DPUBLISHING=1"), FRAMES_LIBRARIES),
            Program("DevicesTest.exe", (*in_source("DevicesTest.cpp"), *DEVICE_SOURCES), (*OPTIONS, "/DDEVELOPMENT=1"), ("user32.lib",)),
            Program("BridgeTest.exe", (*in_source("BridgeTest.cpp"), *in_core("Effects/FrameGeneration/Vulkan/VulkanBridgeFG", "Effects/FrameGeneration/Vulkan/VulkanSharedImages", "Utils/DXGI/DXGIFormat",
                                       "Utils/Vulkan/VulkanFormat")), (*OPTIONS, "/DLUMA_USE_FG_BRIDGE=1"))]
HELPER_END = tuple(in_source("HelperEndTest.cpp"))
PROGRAMS += [Program("HelperEndTest.exe", HELPER_END, OPTIONS), Program("Luma-Upscaler.exe", HELPER_END, (*OPTIONS, "/DTEST_HELPER")),
             Program("HelperEndLuma.dll", (*HELPER_END, *in_core("Effects/FrameGeneration/FGBridgeProcess", "System/UpscalerProcess")), (*OPTIONS, "/LD", "/DTEST_LUMA", "/DLUMA_USE_FG_BRIDGE=1"))]
main("LumaFrameGenerationTest", PROGRAMS, [("the swapchain and the settings", "SwapchainTest.exe"), ("the providers of a 32 bit game", "SwapchainBridgeTest.exe"), ("the providers", "ProvidersTest.exe"), ("two devices", "DevicesTest.exe"), ("the presented frame", "FramesTest.exe"), ("the submissions that wait for its inputs", "PacingTest.exe"), ("the same in Publishing", "PacingPublishingTest.exe"), ("the 64 bit helper's swapchain", "BridgeTest.exe"), ("the 64 bit helper's end", "HelperEndTest.exe")], X64)
