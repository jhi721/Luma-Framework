"""Stdio MCP bridge for Luma's DEVELOPMENT builds: the 1.0 addon (Source/Core/includes/mcp_server.inl) and Luma 2 (Luma2/Source/Core/Mcp).

One bridge serves both, a tool or argument only one of them has says so in its description. A build answers a tool it doesn't have with an error.

A Development build serves "\\\\.\\pipe\\luma-mcp-<pid>" from its load, and runs the requests at present.
This process advertises the tools up front, connects lazily (and reconnects after game restarts),
and post-processes readbacks: decodes DXGI formats, computes channel statistics and writes a PNG preview.

Needs Python 3 with numpy. Register it in .mcp.json, with the repository as the working directory:
  "luma": { "type": "stdio", "command": "python", "args": ["Scripts/luma_mcp.py"] }
"""

import collections
import contextlib
import ctypes
import difflib
import fnmatch
import functools
import glob
import json
import math
import os
import queue
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

# OpenBLAS commits a buffer per core at import (~490 MB on 24 threads), in every session's bridge; nothing here uses BLAS
os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")


class LazyNumpy:
    """Imports numpy at its first use: most sessions' bridges never read a pixel"""

    def __getattr__(self, name):
        global np
        import numpy as np
        return getattr(np, name)


np = LazyNumpy()

PIPE_DIR = "\\\\.\\pipe\\"
PIPE_PREFIX = "luma-mcp-"
# Dual era: modern requests carry their version in "_meta" (stateless), legacy clients open with "initialize"
MODERN_VERSIONS = ("2026-07-28",)
LEGACY_VERSIONS = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")
META = "io.modelcontextprotocol/"
SERVER_INFO = {"name": "luma", "version": "1"}
LIST_TTL_MS = 3_600_000  # The tool list is fixed for the process lifetime

# Every tool also takes "pid" (pick a game when several run) and "timeout_ms" (the backend's default and clamp).
TIMEOUT_MS, TIMEOUT_MS_RANGE = 15000, (100, 600000)
COMMON = {
    "pid": {"type": "integer", "description": "Game process id, only needed when several Luma games run (see luma_list_games)"},
    "timeout_ms": {"type": "integer", "description": f"How long to wait for the game (default {TIMEOUT_MS})"},
}
TARGET = {
    "index": {"type": "integer", "description": "Entry index from luma_trace_list (preferred)"},
    "hash": {"type": "string", "description": "Shader hash (0x12345678), used when no index is given"},
    "instance": {"type": "integer", "description": "Nth draw of that shader in a frame, with hash (default 0)"},
}
# Computed by this bridge on the read back pixels, never sent to the game
ANALYSIS = {
    "preview": {"type": "boolean", "description": "Write a PNG preview (default true)"},
    "region": {"type": "array", "items": {"type": "integer"}, "description": "[x, y, w, h]: stats inside it and outside it (e.g. the render scale sub-rect)"},
    "row_bands": {"type": "integer", "description": "Split the height in N bands: exact-zero fraction and mean per band (flicker/black stripes)"},
    "laplacian": {"type": "boolean", "description": "Variance of the Laplacian of mean(rgb), a sharpness measure (inside/outside region too)"},
    "threshold": {"type": "number", "description": "Count values whose magnitude (first 2 channels, e.g. motion vectors) is above it"},
}
READ_TARGET = {
    "view": {"type": "string", "description": "rtv (default), srv, uav, depth, stencil, swapchain, ui, registered:<name>"},
    "slot": {"type": "integer", "description": "View slot (default 0); on D3D12 srv/uav slots are the packed entries luma_trace_get lists (with register/space); on Vulkan the binding, and with view=swapchain its place in a present with several swapchains"},
    "space": {"type": "integer", "description": "Vulkan (Luma 2): the descriptor set (default 0)"},
    "mip": {"type": "integer", "description": "Mip level (default 0)"},
    "replaced": {"type": "boolean", "description": "Read the bindings of Luma's replaced pass (default true) or the original ones"},
    "original": {"type": "boolean", "description": "Luma 2: read the game's texture instead of Luma's upgraded or scaled mirror of it"},
    "composed": {"type": "boolean", "description": "Luma 1.0, D3D12, with view=swapchain: read the back buffer after Luma's display composition instead of before it (an error if the composition doesn't draw)"},
}
SWEEP_ONE_SHOTS = ("perf_test", "dump_*", "*_measure", "mv_dump", "mv_log_tiebreak", "core.log_vram", "core.debug_draw*")  # They run something once instead of holding a value, or are what the reads use
COMPARE_OPTIONS = {
    "region": ANALYSIS["region"],
    "rect_a": {"type": "array", "items": {"type": "integer"}, "description": "[x, y, w, h] of a to compare"},
    "rect_b": {"type": "array", "items": {"type": "integer"}, "description": "[x, y, w, h] of b to compare"},
    "metrics": {"type": "array", "items": {"type": "string"},
                "description": "Per image on the plain mean of the first 3 channels (stored encoding, not luminance): mean, below:<t> (fraction "
                               "under t, e.g. deep AO), detail (mean |x - 2x2 box average|); correlation (Pearson, a vs b); and flip "
                               "(NVIDIA FLIP of b against reference a, x100: HDR-FLIP for float readbacks, LDR-FLIP otherwise, + error map png)"},
}
OUT_DIR = {"out_dir": {"type": "string", "description": "%TEMP%\\luma-mcp (default) or a subfolder of it"}}  # The backend refuses anything else
BRIDGE_ONLY_ARGS = set(ANALYSIS) | {"rows", "save_as"}


# Captures and readbacks leave only artifacts in %TEMP%\luma-mcp
READ_ONLY = {"readOnlyHint": True, "openWorldHint": False}
# Live state changes (not saved to the config) or a dump file
LIVE_WRITE = {"readOnlyHint": False, "destructiveHint": False, "idempotentHint": True, "openWorldHint": False}
ONE_SHOT = {**LIVE_WRITE, "idempotentHint": False}  # Some knobs fire once (perf_test, dump_*)
# Writes into the repository's replay cases or baselines, replacing what is there
REPLACES_FILES = {**LIVE_WRITE, "destructiveHint": True}


def tool(name, description, properties=None, required=None, annotations=READ_ONLY, common=COMMON):
    schema = {"type": "object", "properties": {**(properties or {}), **common}}
    if required:
        schema["required"] = required
    return {"name": name, "description": description, "inputSchema": schema, "annotations": annotations}


TOOLS = [
    tool("luma_list_games", "List running games that expose the Luma dev MCP pipe (Development builds only).", common={}),
    tool("luma_status", "Game, resolutions, swapchain formats (real, after Luma upgrades), mod state, replaced shader count, compilation error flag, process address space use (x86 OOM watch). "
         "Answers even when the game stopped presenting (presenting=false, ms_since_present, pending_jobs, active_tool): the other tools would time out then. luma=2: the game runs Luma 2."),
    tool("luma_log", "Tail of the log Luma and the game mods write (the game's ReShade.log, Luma 2: Luma.log; e.g. the per 300 frames motion vector stats), optionally filtered by a regex.",
         {"pattern": {"type": "string", "description": "Python regex, lines matching it are kept"},
          "lines": {"type": "integer", "description": "Last N (matching) lines, default 200"},
          "log_path": {"type": "string", "description": "Explicit log file (works without a running game)"}}),
    tool(
        "luma_trace_capture",
        "Capture one frame with Luma's own frame trace. Unlike RenoDX DevKit it includes Luma's injected passes as type custom entries "
        "(Luma SMAA, RCAS, Bloom, Super Resolution, XeGTAO, display composition, redirected copies/UI, and what a game mod traces itself), "
        "merged deferred context work, clears/copies, and which shader variant ran. With 'trigger' it waits for a frame that draws that shader, at no cost to "
        "the game (it only counts draws), and captures the frame after it. "
        "With 'frames' it captures several frames and returns draws per shader hash per frame (a capture spans two presents). "
        "'Did X draw at all' over a long window: trigger=<hash> max_frames=<N> (trigger_found).",
        {"trigger": {"type": "string", "description": "Shader hash that must appear in the captured frame"},
         "max_frames": {"type": "integer", "description": "Frames to wait for the trigger (default 3600, max 36000; 120 with every_frame). Pass a timeout_ms that lasts as long"},
         "every_frame": {"type": "boolean", "description": "With trigger: capture every frame until one contains the shader. Very slow in play, only for a pass that draws in single frames"},
         "frames": {"type": "integer", "description": "Consecutive captures to count draws per hash over (no trigger, max 600)"},
         "top": {"type": "integer", "description": "With frames: most drawn hashes returned (default 64)"},
         "summary": {"type": "boolean", "description": "With frames: frames_seen/min/max per hash instead of the per frame array (long windows)"},
         "save_as": {"type": "string", "description": "Store the capture's entry list under this name for luma_trace_diff"},
         "device": {"type": "integer", "description": "Luma 1.0, D3D12, a game with several devices: index (luma_status devices) of the one the capture records, kept for the next captures "
                    "and luma_trace_list/get; the presenting one by default. Readbacks at the entries of another device are refused"}},
    ),
    tool(
        "luma_trace_diff",
        "Diff two captures stored with luma_trace_capture save_as (e.g. SR off vs on): aligned inserted/removed/changed blocks, and shaders whose draw counts differ.",
        {"a": {"type": "string", "description": "save_as name of the first capture"}, "b": {"type": "string", "description": "save_as name of the second capture"},
         "max_blocks": {"type": "integer", "description": "Default 60"}}, ["a", "b"], common={},
    ),
    tool(
        "luma_trace_list",
        "List entries of the last capture (compact). Hides VS entries, bindings and buffer writes by default (like the dev UI). "
        "Luma 2 lists each draw or dispatch once, by its primary shader (PS, else VS, else CS), with all its stages in 'stages'. "
        "'linked': the pipeline is linked from libraries. The game can draw with an optimized one, whose shaders have other hashes, once that's compiled. "
        "Fields: index, type, stage, hash, tags (the game's shader lists containing it, e.g. uber / post / ui), replaced (none/file/patch_*), "
        "upgrade_flags (^ input upgraded, v output upgraded, \\ / scaled), rt0, blend (shader draws: RT0 blends), depth (depth/stencil state, with a depth buffer bound), "
        "copy_kind, note (the game's own per draw decision, e.g. mv / jitter / unpatched / mv_reject=N), variant (patched: the clone ran), "
        "override (what the draw ran with instead of the recorded state: ps = the pixel shader the game mod's draw hook left bound, blend = it left another blend state, "
        "viewport_scaled = Luma scaled the viewports to a scaled target), seq (record order in its command list), thread and submit (D3D12: the recording thread, "
        "and the order the capture executed the lists in, one per list of an ExecuteCommandLists call).",
        {"type": {"type": "string", "description": "shader, custom, copy, clear, present, cpu_read, cpu_write, ..."},
         "hash": {"type": "string", "description": "Only entries of this shader (0x12345678); Luma 2: a call with it at any stage"},
         "stage": {"type": "string", "description": "PS, VS, CS, GS; Luma 2: a call with a shader of that stage"},
         "variant": {"type": "string", "description": "Luma 2: only shader entries that ran this variant: original, file, patch"},
         "filter": {"type": "string", "description": "Luma 2: part of a shader hash or debug name at any stage of the call, or of a Luma pass name, any case"},
         "cancelled_only": {"type": "boolean", "description": "Luma 2: only shader entries the draw callbacks skipped or replaced"},
         "upgraded_only": {"type": "boolean", "description": "Luma 2: only entries reading or writing an upgraded/mirrored resource"},
         "scaled_only": {"type": "boolean", "description": "Luma 2: only entries with scaled mirrors, viewports, scissors, or copies"},
         "resource": {"type": "string", "description": "Resource id (the 'resource' field of luma_trace_get) read or written by the entry"},
         "rt": {"type": "string", "description": "Luma 1.0: resource id written as a render target (or the target of a copy/clear) by the entry"},
         "tag": {"type": "string", "description": "Luma 1.0: only shaders in this game shader list (the 'tags' field, e.g. uber, post, ui); an unknown tag matches nothing"},
         "note": {"type": "string", "description": "Luma 1.0: only entries whose note contains this text (e.g. mv)"},
         "depth_test": {"type": "boolean", "description": "Luma 1.0: pixel shader draws that test depth (true: a depth buffer bound and a test-only or test-and-write state) or don't (false)"},
         "blend": {"type": "boolean", "description": "Luma 1.0: pixel shader draws that blend into RT0 (true) or overwrite it (false; D3D11 counts a no-op blend as off)"},
         "replaced_only": {"type": "boolean", "description": "Only entries whose shader Luma replaced or patched"},
         "overridden_only": {"type": "boolean", "description": "Luma 1.0: only entries that ran with something else than the recorded state (a patched variant or an 'override')"},
         "include_vs": {"type": "boolean", "description": "Also list vertex shader entries"},
         "include_bindings": {"type": "boolean", "description": "Also list resource binding entries"},
         "include_buffer_writes": {"type": "boolean", "description": "Also list buffer map/update entries. Vulkan: vkCmdUpdateBuffer, and maps, unmaps, flushes and invalidates of memory; "
                                   "what the game writes to coherent memory it keeps mapped is no call, so it isn't listed"},
         "offset": {"type": "integer", "description": "First filtered entry returned, for paging"}, "limit": {"type": "integer", "description": "Default 300"}},
    ),
    tool(
        "luma_trace_get",
        "Full state of one captured entry (with the luma_trace_list fields, tags included): RTV/SRV/UAV/DSV resource and view formats and sizes, blend per RT, depth/stencil (func, write, stencil ref/ops), "
        "rasterizer (cull, scissor enable, depth clip/bias), all viewports and scissor rects, samplers (filter, address, mip bias), bound cbuffers (with D3D11.1 ranges), "
        "input layout, draw/dispatch arguments, copy kind/regions (copy, region, resolve, buffer), the source/target resources of copies, clears, CPU writes and Luma passes, clear values, custom shader file and compilation errors. "
        "The state is recorded before the game mod's draw hook runs; 'variant' and 'override' say what the draw ran with instead (D3D11: the patched variant the hook drew with "
        "or left bound, a pixel shader or blend state it left bound; both APIs: viewports Luma scaled). A hook that swaps another shader, blend or viewport (or a D3D12 PSO) "
        "and restores it around its own draw stays invisible: read the result with luma_read_resource.",
        {"index": {"type": "integer", "description": "Entry index from luma_trace_list"}}, ["index"],
    ),
    tool(
        "luma_read_resource",
        "Read back a view of a pass right after it drew (the frame after the call, not a stale live read). Works for any format, including depth/stencil, "
        "3D LUTs, arrays, MSAA (resolved), BC, r16/rg16, r11g11b10. Writes the raw .bin + .json meta, returns per-channel stats (min/max/mean/percentiles, "
        "NaN/Inf/negative/above 1/exact zero) and a PNG preview path. PS and CS passes only (use the PS entry of a draw; D3D12 entries are whole draws). "
        "view=swapchain or ui reads the back buffer or Luma's UI texture at present (before display composition; D3D12: composed=true reads the swapchain after it), no pass needed. view=registered:<name> "
        "reads one of Luma's own textures (SMAA input/predication mask/output, GTAO depth mips, motion vectors, core.bloom with mip=, core.smaa_edges...; "
        "see luma_dev_values kind texture) at present: its last content, usually this frame's. "
        "D3D12: view=srv needs index and reads the resource right after the entry that last wrote it (draw, dispatch, copy, resolve or clear; "
        "producer_index). Copy, resolve and clear entries read by index what they wrote (rtv, or depth/stencil); uploads, UAV clears and buffer copies "
        "are refused, resolves re-run in the game's mode (resolve_mode). No ui view; registered: views are Luma's own textures (core.smaa_edges, core.smaa_weights, core.bloom with mip=, core.sr_output). "
        "Luma 2: also its own fullscreen passes by index (D3D12: rtv and srv; Vulkan: rtv, uav and the srv given to the pass), but no ui or composed reads, and registered: on Vulkan only (luma_status lists the textures); D3D12 reads an SRV after the call, no depth, "
        "stencil or MSAA; D3D11 no passes on a deferred context.",
        {**TARGET,
         **READ_TARGET,
         **OUT_DIR,
         **ANALYSIS},
    ),
    tool(
        "luma_read_pass",
        "Read several views and constant buffers of one pass in one call, all from the same frame, so they match each other in motion (luma_read_resource and "
        "luma_read_cbuffer calls each read another frame). Each read has the fields those tools return, or its own error; the reads of a call can add up "
        "to 2 GB (256 MB in a 32 bit game). D3D12: SRVs are read after the entry that wrote them (producer_index), in the same frame; same_frame=false: "
        "the game never executed the passes of these reads in one frame, so they can be a frame apart.",
        {**TARGET,
         "reads": {"type": "array", "items": {"type": "string"}, "description": "rtv:<slot>, srv:<slot>, uav:<slot>, cb:<slot>, depth, stencil, "
                   "e.g. [\"srv:0\", \"srv:3\", \"rtv:0\", \"depth\", \"cb:0\"]; slots as in luma_read_resource and luma_read_cbuffer; Vulkan (Luma 2): \"srv:<binding>@<set>\""},
         "max_mb": {"type": "integer", "description": "Lowers what several reads can add up to: the ones that don't fit get an error"},
         "replaced": READ_TARGET["replaced"], "original": READ_TARGET["original"], **OUT_DIR, **ANALYSIS}, ["reads"],
    ),
    tool(
        "luma_debug_draw",
        "Luma 2, Development: show a view of a captured call on screen instead of the game's image, live, every frame (the trace panel's debug draw). Look at it, or read it with "
        "luma_read_resource view=swapchain. Name the call by index (luma_trace_list) or by hash and instance, or name a texture by its resource id. The reply comes some frames later "
        "and tells what is shown: size, format, or the 'problem' it isn't for. Without arguments: the state. off=true: the game's image again.",
        {**TARGET,
         "resource": {"type": "string", "description": "Instead of a call: the resource id luma_trace_get shows"},
         "view": {"type": "string", "description": "rtv (default), srv, uav, depth or stencil. Vulkan shows a stencil and integer formats divided by 255 (D3D: not decoded)"},
         "slot": {"type": "integer", "description": "Its slot, as in luma_read_resource (default 0)"},
         "space": {"type": "integer", "description": "Register space, on Vulkan the descriptor set (default 0)"},
         "mip": {"type": "integer", "description": "Mip shown (default 0)"},
         "options": {"type": "string", "description": "What the panel's checkboxes and sliders set, e.g. \"tonemap=0,show_alpha=1\"; the reply lists them. D3D11 and Vulkan, of the shown call: "
                     "freeze_inputs=1 (it keeps reading its first inputs), disable_blends=1, replaced_pass=1 (what the game mod drew in place of the call); 'option_problem' says why one isn't applied"},
         "off": {"type": "boolean", "description": "Show the game's image again"}},
        annotations=LIVE_WRITE,
    ),
    tool(
        "luma_compare",
        "Per-pixel difference of two readbacks (.bin paths from luma_read_resource / luma_sr_capture, e.g. an A/B with a dev toggle): abs diff stats, the max's position, diff.png. "
        "rect_a/rect_b crop first; if the sizes still differ the smaller is stretched bilinearly to the bigger (e.g. a render scale sub-rect vs a 100% readback).",
        {"a": {"type": "string", "description": "Reference .bin path (its .json meta must sit next to it)"}, "b": {"type": "string", "description": "Compared .bin path"},
         **COMPARE_OPTIONS}, ["a", "b"], common={},
    ),
    tool(
        "luma_capture_pass",
        "Save a replaced full screen pixel shader pass (trace entry index) as an offline replay case: its SRVs, cbuffers, samplers and render "
        "targets at full size (zlib), the shader path and the exact compile defines. An offline replayer can then run the CURRENT "
        "HLSL on WARP and FLIP-compares it to the captured output, without the game. Everything is read from one frame. Refused: blending, depth/stencil tests, a scissor that cuts the target, UAVs.",
        {"index": {"type": "integer", "description": "Entry index of the replaced PS draw from luma_trace_list"},
         "case": {"type": "string", "description": "<game>/<scene>, e.g. tw2/tonemap_day"},
         "max_flip": {"type": "number", "description": "Pass threshold, FLIP mean x100 (default 1.0; replay.py --accept recalibrates)"},
         "overwrite": {"type": "boolean", "description": "Replace an existing case of that name (refused otherwise)"}},
        ["index", "case"], annotations=REPLACES_FILES,
    ),
    tool(
        "luma_golden",
        "Golden image check of a readback (.bin from luma_read_resource view=swapchain etc.) against the accepted baseline of a case on one backend "
        "(native, dgvoodoo-2.87.3, dxvk...: each draws differently, so each has its own baseline). Passes when FLIP mean x100 <= the case's max_flip; "
        "error images are kept only on failure. accept=true makes the readback the baseline (only after looking at it: never to silence a failure). "
        "Baselines: %LUMA_BASELINES% or _tools/baselines, as <case>/<backend>.bin/.json/.golden.json.",
        {"path": {"type": "string", "description": "The .bin to check"},
         "case": {"type": "string", "description": "<game>/<scene>, e.g. mele/me2_normandy_menu"},
         "backend": {"type": "string", "description": "What drew the image: native, dgvoodoo-<version>, dxvk..."},
         "accept": {"type": "boolean", "description": "Replace the case's baseline with this readback instead of checking it"},
         "max_flip": {"type": "number", "description": "On accept: the case's threshold, FLIP mean x100 (default: kept, else 1.0; calibrate on the scene's "
                                                       "luma_ab noise floor)"}},
        ["path", "case", "backend"], annotations=REPLACES_FILES, common={},
    ),
    tool(
        "luma_ab",
        "A/B a dev value on one readback in one call: per repeat sets 'a', waits 'settle' frames, reads back, same for 'b', in a random order and with random extra "
        "frames (a light blinking in step with a, b, a, b would look like a difference); restores the original value "
        "even on failure. Returns a vs b diffs and the noise floor (a vs a, b vs b across repeats: the scene's own drift) with within_noise. "
        "Target arguments as luma_read_resource (index/hash/instance, view, slot, mip; view=swapchain needs no pass).",
        {"name": {"type": "string", "description": "Toggle, float or int from luma_dev_values"},
         "a": {"type": ["string", "number", "boolean"], "description": "First value"}, "b": {"type": ["string", "number", "boolean"], "description": "Second value"},
         "settle": {"type": "integer", "description": "Frames waited after each change, plus 0 to as many random ones (default 8; TAA/upscaler history needs more)"},
         "repeats": {"type": "integer", "description": "Reads per side (default 3, max 8), 2+ gives a noise floor"},
         "seed": {"type": "integer", "description": "Repeats the order and waits of an earlier result"},
         **TARGET, **READ_TARGET, **COMPARE_OPTIONS},
        ["name", "a", "b"], annotations=ONE_SHOT,
    ),
    tool(
        "luma_perf",
        "Frame times over a window: CPU present to present and the GPU timestamp span between the same points (it includes GPU idle time when "
        "CPU bound), median/p95/min/max. Uncap the frame rate and disable vsync first (a cap lowers clocks). With name + values: interleaved "
        "rounds over a dev value's values (order rotated per round), medians per value, original value restored.",
        {"frames": {"type": "integer", "description": "Measured frames per window (default 120)"},
         "settle": {"type": "integer", "description": "Frames skipped first (default 30)"},
         "name": {"type": "string", "description": "Dev value to sweep (e.g. render_scale, perf_test)"},
         "values": {"type": "array", "items": {"type": ["string", "number", "boolean"]}, "description": "Values of name to measure, needed with name"},
         "rounds": {"type": "integer", "description": "Sweep rounds (default 3)"}},
        annotations=ONE_SHOT,
    ),
    tool(
        "luma_read_cbuffer",
        "Read a constant buffer bound to a pass at draw time (VS, PS or CS). Returns float4 rows with float and uint views. "
        "With 'frames' it reads it on N consecutive frames (jitter sequences, camera latches, half rate updates) and reports which rows change. "
        "D3D12: root constants come from the bound values; constant buffer views only from UPLOAD heaps (DEFAULT heap ones are refused, their state "
        "isn't known). Luma 2: also its own fullscreen passes by index (LumaData, LumaSettings), as the capture recorded them, one frame.",
        {**TARGET, "slot": {"type": "integer", "description": "Constant buffer register b<slot> (D3D12: the packed entry luma_trace_get lists, with register/space)"},
         "register": {"type": "integer", "description": "Instead of slot: the shader register b<register> (D3D12: the draw's entry with that register and space; the error lists the draw's registers. D3D11: same as slot)"},
         "space": {"type": "integer", "description": "D3D12: the register space (default 0), with register; Luma 2: with slot. Vulkan: the descriptor set, 1000 for the push constants (slot 0)"},
         "indirect": {"type": "boolean", "description": "Luma 1.0, D3D12, an ExecuteIndirect() entry: read its commands from the argument buffer instead (up to 32, each argument's "
                      "32 bit values in the signature's order; luma_trace_get lists the arguments)"},
         "frames": {"type": "integer", "description": "Consecutive frames to read (default 1)"},
         "rows": {"type": "string", "description": "With frames: float4 rows to print per frame, e.g. \"0-3,12\" (default: the rows that change)"}},
        [],
    ),
    tool(
        "luma_watch",
        "Wait for something rare while the game is played: up to 8 named watches live in the game, across calls and sessions, until cleared or the device is destroyed. "
        "action=set, let the user play, then action=read: the events (frame, local time, values, 'record' dev values), how many frames were watched / sampled / missed "
        "and the last, lowest and highest values, so 'nothing happened' differs from 'the pass never drew'. Sources: draws (times the shader drew per frame), value (a dev value or counter), cbuffer (32 bit "
        "values of a constant buffer at a draw, as the game bound it). Conditions: changed (every frame that differs from the last), nonfinite and outside (an 'enter' "
        "event when it starts, 'leave' when it ends). Cheap enough to leave on in play. It can't look at texture contents.",
        {"action": {"type": "string", "description": "set, read (default) or clear"},
         "name": {"type": "string", "description": "The watch (set replaces the one of that name; read and clear take all without it)"},
         "source": {"type": "string", "description": "set: draws, value or cbuffer"},
         "condition": {"type": "string", "description": "set: changed (default), nonfinite or outside (with min and/or max)"},
         "min": {"type": "number", "description": "Condition outside: the lowest value that is inside"}, "max": {"type": "number", "description": "Condition outside: the highest value that is inside"},
         "value": {"type": "string", "description": "Source value: the dev value's name"},
         "hash": {"type": "string", "description": "Sources draws and cbuffer: shader hash (0x12345678)"},
         "instance": {"type": "integer", "description": "Source cbuffer: Nth draw of that shader in a frame (default 0)"},
         "slot": {"type": "integer", "description": "Source cbuffer: as in luma_read_cbuffer (default 0)"},
         "register": {"type": "integer", "description": "Source cbuffer: b<register>, instead of slot"}, "space": {"type": "integer", "description": "D3D12: the register space, with register; Luma 2: with either"},
         "offset": {"type": "integer", "description": "Source cbuffer: first 32 bit value (c<row>.<column> is row * 4 + column; default 0)"},
         "count": {"type": "integer", "description": "Source cbuffer: 32 bit values watched (default 4, max 64)"},
         "record": {"type": "array", "items": {"type": "string"}, "description": "Up to 16 dev values written with every event (read when it is logged; 1-3 frames after the draw for a cbuffer)"},
         "trace_on_hit": {"type": "boolean", "description": "Capture one frame (as luma_trace_capture) after the first event: trace_frame in the read, then luma_trace_list. A later capture replaces it"},
         "limit": {"type": "integer", "description": "read: last events returned per watch (default 32, max 256 are kept)"}},
        annotations=LIVE_WRITE,
    ),
    tool(
        "luma_sweep",
        "Regression sweep of the game's dev values in one call: every toggle flipped, every int through its values (up to 8), every ranged float at its min and max. After each change it "
        "reads one target and checks new NaN/Inf, compilation errors, new WARN/ERROR lines in the log, presenting, and the difference with the original value against "
        "the scene's own noise. Verdicts: fail (with reasons, its readback is kept), changed, no_change (NOT proven to work: maybe a condition is off in this scene). Every value is restored and checked at the end, "
        "also on a cancel. The full report is a file written as it goes. Hold the scene still, or its motion hides small changes. Target arguments as luma_read_resource; view=swapchain by default.",
        {"filter": {"type": "string", "description": "Only names containing it"},
         "exclude": {"type": "array", "items": {"type": "string"}, "description": "Names to skip, wildcards allowed. Always skipped as one-shot, also with include_core: " + ", ".join(SWEEP_ONE_SHOTS)},
         "include_core": {"type": "boolean", "description": "Also Core's own values that aren't one-shot (core.*, Luma 2: Luma.* and Development.*; default false)"},
         "settle": {"type": "integer", "description": "Frames waited after each change (default 8; TAA/upscaler history needs more)"},
         **TARGET, **READ_TARGET},
        annotations=ONE_SHOT,
    ),
    tool("luma_dev_values", "The game's registered knobs: toggles, floats, ints (with their range), per frame counters (e.g. motion vector draws, matches, "
         "refusals by reason) and Luma textures (format/size, read with luma_read_resource view=registered:<name>). Core ones start with \"core.\" "
         "(hide_ui, frame_sleep_ms, force_disable_display_composition, ...). Luma 2: every toggle, int and float setting by its key (group: who registered it, "
         "options: an int's labels), and the counters and values the game registered; no textures.",
         {"filter": {"type": "string", "description": "Substring of the name"}}),
    tool("luma_set_dev_value", "Change a registered toggle, float or int live (A/B tests; counters and textures are read only). Ints are range checked. "
         "Some are persisted user settings (smaa_enable, rcas_sharpness, gtao_*...): this bypasses the config, nothing is saved. perf_test runs the "
         "game's Performance Test mode like its combo. One-shots (smaa_pred_measure, dump_*) disarm themselves; read their result with luma_log. "
         "Luma 2: the values are its settings, so a change IS saved, like the overlay's: put the old value back.",
         {"name": {"type": "string", "description": "Exact name from luma_dev_values"}, "value": {"type": "string", "description": "true/false or 1/0 for toggles, a number otherwise"}}, ["name", "value"],
         annotations=ONE_SHOT),
    tool(
        "luma_sr_state",
        "What the game feeds DLSS/FSR: settings (render/output size, hdr, inverted depth, MV scale, jittered MVs, auto exposure, preset), the last draw "
        "(jitter, reset, pre-exposure, FOV, near/far, input formats/sizes), init/deinit/update counts, gpu_ms (smoothed GPU time of the SR draw, -1 on a D3D11 deferred context), and per draw history (jitter sequence with its Halton phase, Luma frame % jitter phases as GetSRJitter gives it, resets, failures).",
        {"history": {"type": "integer", "description": "History rows (default 32, max 256)"}},
    ),
    tool(
        "luma_sr_capture",
        "Copy the next DLSS/FSR draw's inputs (color, motion vectors, depth, exposure, reactive/T&C masks) and output, and read them back with stats and previews. "
        "luma_frame/frame_index are the draw's; the .bin file names carry the later frame of the readback.",
        {"max_frames": {"type": "integer", "description": "Frames to wait for an upscaler draw (default 30)"},
         **OUT_DIR, **ANALYSIS},
    ),
    tool("luma_shader_list", "Live shaders the game created: hash, stage, replaced, pipelines, shader model, size, and used slots (cbs/srvs/uavs/rtvs/samplers) from reflection.",
         {"stage": {"type": "string", "description": "VS, PS, CS, GS"},
          "replaced_only": {"type": "boolean", "description": "Only shaders Luma replaced or patched"},
          "include_unloaded": {"type": "boolean", "description": "Also shaders loaded earlier without a live pipeline now"},
          "offset": {"type": "integer", "description": "First matched shader returned, for paging"}, "limit": {"type": "integer", "description": "Default 200, 'matched' vs 'returned' says more remain"}}),
    tool("luma_mv_patches", "Core's motion vector module's patch caches (1.0: SceneMotionVectors, dgVoodoo D3D9 games: Dead Space, Mirror's Edge, MGR, Vanquish, Bayonetta; Luma 2: "
         "Effects/MotionVectors, D3D11): each game shader the motion vector or reactive mask patch was tried on, by stage and patch kind, patched or refused with the reason (else only in the log), "
         "a vertex shader's camera_offset (vc4 bytes) and the cache variant (previous vertices layout, replacement version), plus totals. "
         "Find a hash's draws with luma_trace_list hash=<hash>. Games calling MotionVectorPatch directly (1.0: ME, Witcher, BL, SR4, P5S, MoHA, MELE) aren't covered. "
         "Luma 2 also gives 'devices': the module's mode (masks_only: a game with its own motion vectors), the last complete frame's counts and its live textures (mv_mask_draws: "
         "what the blended draws wrote; mv_reactive, mv_transparency: the upscaler's masks), by the resource id and debug name luma_trace_get shows (the super resolution "
         "pass' Reactive and Transparency). luma_read_resource can't read them by name.",
         {"refused_only": {"type": "boolean", "description": "Only the refused shaders"},
          "stage": {"type": "string", "description": "VS or PS"},
          "offset": {"type": "integer", "description": "First matched shader returned, for paging"}, "limit": {"type": "integer", "description": "Default 200, 'matched' vs 'returned' says more remain"}}),
    tool("luma_dump_shader", "Write a loaded shader's original bytecode (.cso) to Luma's dump folder, for offline disassembly (Scripts/dxbc.py).",
         {"hash": {"type": "string", "description": "Shader hash (0x12345678)"},
          "decompile": {"type": "boolean", "description": "Luma 2: also decompile it to HLSL ('decompiled' is the file, 'decompiler' the tool): DXBC with 3DMigoto's, DXIL with RenoDX's, "
                                                          "SPIR-V with the Vulkan SDK's SPIRV-Cross, which writes GLSL for what HLSL can't say. 'decompile_error' says why it couldn't"}}, ["hash"], annotations=LIVE_WRITE),
    tool(
        "luma_shader_state",
        "Without hash: every replaced pipeline (file or patch) and the compilation error log. With hash: its pipelines, replacement kind, custom shader file and errors.",
        {"hash": {"type": "string", "description": "Shader hash (0x12345678)"}, "disasm": {"type": "boolean", "description": "Include the replacement's disassembly"},
         "variant": {"type": "string", "description": "Luma 2, with hash: force what its binds take from now on (original, file, patch), auto to clear"},
         "action": {"type": "string", "description": "Luma 2, with hash: what its calls do from now on: normal, skip, or purple (D3D11 and Vulkan, pixel and compute shaders: they write purple, "
                                                     "to find on screen what one draws). 'action_error' says why it can't run purple"}},
    ),
    tool("luma_reload_shaders", "Recompile and reload Luma's custom shaders (like the dev UI button) and return the compilation error log.",
         {"unload": {"type": "boolean", "description": "Unload them instead. Shader objects a game mod keeps itself (e.g. XeGTAO's compute shaders) keep running: "
                                                       "test a missing-shader fallback with the feature's dev toggle"}}, annotations=LIVE_WRITE),
    tool("luma_get_settings", "Luma global settings (display mode, peak/paper white), the 10 dev settings with names/ranges, raw game settings slots, and shader defines. "
         "Luma 2: every setting by its key (value, default, range or options, whether it can change now), and the compile defines."),
    tool(
        "luma_set_setting",
        "Change a setting live (not saved to the config). name: display_mode (SDR, HDR, SDR on HDR; the HDR modes need the display's HDR on, "
        "the mode's peak/paper white load as in the overlay), scene_peak_white, scene_paper_white, ui_paper_white, dev:<index>, game:<index>, "
        "define:<NAME> (defines need luma_reload_shaders). Luma 2: name is a setting's key from luma_get_settings, and the change is saved.",
        {"name": {"type": "string", "description": "Luma 2: a key from luma_get_settings. Luma 1.0: display_mode, scene_peak_white, scene_paper_white, ui_paper_white, dev:<index>, game:<index> or define:<NAME>"},
         "value": {"type": "string", "description": "A number (or 0/1), Luma 2: also an option's label; display_mode: SDR, HDR, SDR on HDR (or 0, 1, 2)"}, "as_uint": {"type": "boolean", "description": "For game:<index>, write the raw uint bits"}},
        ["name", "value"], annotations=LIVE_WRITE,
    ),
    tool("luma_fg_state", "Luma 2: active frame generation backend, SDK version, low latency, captured inputs, and presented frames."),
    tool("luma_dump_stats", "Luma 2, D3D12 and Vulkan, Development: writes Luma/Dump/D3D12Stats.json or VulkanStats.json now (also written with each frame capture): the game's "
         "pipelines, root signatures or pipeline layouts, descriptors, per frame averages and maxima, and its shader lists, for porting research. D3D12: also the bind order before draws. "
         "luma_status.d3d12 has the live counters.", annotations=LIVE_WRITE),
    tool(
        "luma_patch_state",
        "Luma 2 shader patching: the enabled providers, allow_patches (also the core.allow_patches dev value), patched clone count, the loaded DXP recipes "
        "(identity, shader model: SM5, SM6 or SPIRV for Vulkan, stage folder, enabled, the game's registration, env variables with their default/game/user/effective values) and the patched shaders "
        "(method, size, recipes that modified them). With hash: that shader's per recipe reports (steps with rule matches, added resource bindings) and "
        "its pipelines (clone origin, whether the recipe resources resolve now, else draws fall back to the original).",
        {"hash": {"type": "string", "description": "Shader hash (0x12345678)"},
         "include_unmatched": {"type": "boolean", "description": "Also the shaders the recipes ran on without a match"}},
    ),
    tool(
        "luma_set_recipe",
        "Luma 2: enable/disable a DXP recipe or set/reset one of its env variables, like the Patch Settings tab (saved to the config). Waits for the recipes "
        "to reload; pipelines re-patch on their next bind. Env variables the game sets are read only.",
        {"identity": {"type": "string", "description": "Recipe identity from luma_patch_state, e.g. SM5/PS/dithering_fix.recipe.yml, or SPIRV/PS/... for Vulkan"},
         "enabled": {"type": "boolean", "description": "Enable or disable the recipe"},
         "env": {"type": "string", "description": "Env variable name"}, "value": {"type": "string", "description": "The env value (bool as 1/0, or a number)"},
         "reset": {"type": "boolean", "description": "Drop the user value of env, back to the recipe's default"}},
        ["identity"], annotations=ONE_SHOT,
    ),
    tool("luma_reload_patches", "Luma 2: scan for new and edited recipes, then rebuild the patch clones (lazily, on each pipeline's next bind), like the dev UI's "
         "Reload Patches. unload=true unloads the patch clones instead (files are untouched).",
         {"unload": {"type": "boolean", "description": "Unload the patch clones instead"}}, annotations=LIVE_WRITE),
    tool(
        "luma_profile",
        "Luma 2 CPU profiler (Development builds). record=true starts the hitch recorder (~1 kHz sampling of main, presenting, and busiest threads) "
        "and reports frames exceeding factor x median and +min_extra_ms with per-thread busy/wait functions (module+0xRVA or dll!Export). "
        "mark=true reports the last 'seconds' (for non-hitching slowdowns). Without args: status, frame times, causes, culprits, and D3D12 deferred-release stats.",
        {"record": {"type": "boolean", "description": "Start (true, restarts with config) or stop (false) the hitch recorder"},
         "factor": {"type": "number", "description": "Hitch threshold: frame > factor x median (default 2)"},
         "min_extra_ms": {"type": "number", "description": "Hitch threshold: frame > median + this (default 8)"},
         "rate": {"type": "integer", "description": "Samples per second per thread (default 1000)"},
         "threads": {"type": "integer", "description": "Threads sampled (default 16): main, presenting, then busiest"},
         "mark": {"type": "boolean", "description": "Report the last 'seconds' now"},
         "seconds": {"type": "number", "description": "With mark (default 1, max 4)"}},
        annotations=LIVE_WRITE,
    ),
    tool("luma_hitch_list", "Luma 2: hitch recorder reports, newest first: frame/median ms, classified cause with evidence, per-thread busy %, top busy/wait, "
         "timed events, JSON path, and session causes/culprits.",
         {"limit": {"type": "integer", "description": "Default 20"}, "offset": {"type": "integer", "description": "Reports to skip, for paging"},
          "kind": {"type": "string", "description": "hitch or mark"}}),
    tool("luma_hitch_get", "Luma 2: one hitch recorder report (default: newest): cause, evidence, per-thread self/inclusive/wait functions and modules, top stacks, and "
         "recorded events in the window and 2 s before it.",
         {"id": {"type": "integer", "description": "Report id from luma_hitch_list (default: newest)"},
          "thread": {"type": "string", "description": "Thread id, role (main/present) or name substring"},
          "top": {"type": "integer", "description": "Entries per list (default 12)"},
          "stacks": {"type": "integer", "description": "Stacks per thread (default 3)"},
          "frames": {"type": "integer", "description": "Frames per stack (default 40)"},
          "max_threads": {"type": "integer", "description": "Default 4"},
          "events": {"type": "integer", "description": "Latest recorded calls returned (default 40, max 300)"},
          "event_kind": {"type": "string", "description": "Only recorded calls of this kind (see event_summary)"}}),
]
TOOL_PROPERTIES = {t["name"]: set(t["inputSchema"]["properties"]) for t in TOOLS}

# DXGI format id -> (dtype, channels, kind). kind: float, unorm, snorm, uint, bgra, depth24, stencil_hi, float_x8x24, stencil_x24,
# r10g10b10a2(_uint), r11g11b10, r9g9b9e5. sRGB formats keep their encoded values, see SRGB_IDS
FORMATS = {
    2: ("<f4", 4, "float"), 3: ("<u4", 4, "uint"), 6: ("<f4", 3, "float"), 10: ("<f2", 4, "float"), 11: ("<u2", 4, "unorm"),
    12: ("<u2", 4, "uint"), 13: ("<i2", 4, "snorm"), 16: ("<f4", 2, "float"), 17: ("<u4", 2, "uint"),
    21: ("<u4", 2, "float_x8x24"), 22: ("<u4", 2, "stencil_x24"), 24: ("<u4", 1, "r10g10b10a2"), 25: ("<u4", 1, "r10g10b10a2_uint"),
    26: ("<u4", 1, "r11g11b10"), 28: ("<u1", 4, "unorm"), 29: ("<u1", 4, "unorm"), 30: ("<u1", 4, "uint"), 31: ("<i1", 4, "snorm"),
    34: ("<f2", 2, "float"), 35: ("<u2", 2, "unorm"), 36: ("<u2", 2, "uint"), 37: ("<i2", 2, "snorm"), 40: ("<f4", 1, "float"),
    41: ("<f4", 1, "float"), 42: ("<u4", 1, "uint"), 43: ("<i4", 1, "uint"), 45: ("<u4", 1, "depth24"), 46: ("<u4", 1, "depth24"),
    47: ("<u4", 1, "stencil_hi"), 49: ("<u1", 2, "unorm"), 50: ("<u1", 2, "uint"), 51: ("<i1", 2, "snorm"), 54: ("<f2", 1, "float"),
    55: ("<u2", 1, "unorm"), 56: ("<u2", 1, "unorm"), 57: ("<u2", 1, "uint"), 58: ("<i2", 1, "snorm"), 61: ("<u1", 1, "unorm"),
    62: ("<u1", 1, "uint"), 63: ("<i1", 1, "snorm"), 65: ("<u1", 1, "unorm"), 67: ("<u4", 1, "r9g9b9e5"),
    87: ("<u1", 4, "bgra"), 88: ("<u1", 4, "bgra"), 91: ("<u1", 4, "bgra"), 93: ("<u1", 4, "bgra"),
}
# Typeless storage -> the typed format views of it usually use
TYPELESS = {1: 2, 5: 6, 9: 10, 15: 16, 19: 21, 23: 24, 27: 28, 33: 34, 39: 41, 44: 46, 48: 49, 53: 56, 60: 61, 90: 87, 92: 88}
SRGB_IDS = {29, 91, 93}
DEPTH_KINDS = {"depth24", "float_x8x24"}
# Channels packed in one uint32: (shift, bits) of each
PACKED = {"r10g10b10a2": ((0, 10), (10, 10), (20, 10), (30, 2)), "r10g10b10a2_uint": ((0, 10), (10, 10), (20, 10), (30, 2)),
          "r11g11b10": ((0, 11), (11, 11), (22, 10))}
BGRA = [2, 1, 0, 3]


def half_bits_to_float(bits):
    return bits.astype(np.uint16).view(np.float16).astype(np.float32)


def load_texels(path, meta=None):
    """(stored texels [slices*depth, height, width, stored channels], kind, format id used) of a .bin readback, or raises ValueError"""
    if meta is None:
        with open(os.path.splitext(path)[0] + ".json") as f:
            meta = json.load(f)
    fmt = meta["view_format_id"]
    if fmt not in FORMATS:
        fmt = TYPELESS.get(meta["format_id"], meta["format_id"])
    if fmt not in FORMATS:  # Block compressed formats included
        raise ValueError(f"no decoder for {meta['view_format']} / {meta['format']}, the raw rows are in the .bin")
    dtype, channels, kind = FORMATS[fmt]
    item = np.dtype(dtype).itemsize * channels
    width, rows, pitch = meta["width"], meta["rows"], meta["row_pitch"]
    planes = meta["slices"] * meta["depth"]
    data = np.fromfile(path, np.uint8, planes * rows * pitch).reshape(planes, rows, pitch)[:, :, : width * item]
    return data.view(dtype).reshape(planes, rows, width, channels), kind, fmt


def decode(values, kind):
    """The float32 channels of stored texels, see load_texels()"""
    if kind in ("float", "uint"):
        out = values.astype(np.float32, copy=False)
    elif kind == "unorm":
        out = values.astype(np.float32) / np.iinfo(values.dtype).max
    elif kind == "snorm":
        out = np.maximum(values.astype(np.float32) / np.iinfo(values.dtype).max, -1.0)
    elif kind == "bgra":
        out = values[..., BGRA].astype(np.float32) / 255.0
    elif kind == "depth24":
        out = (values & 0xFFFFFF).astype(np.float32) / 16777215.0
    elif kind == "stencil_hi":
        out = (values >> 24).astype(np.float32)
    elif kind == "float_x8x24":
        out = values[..., :1].copy().view(np.float32)
    elif kind == "stencil_x24":
        out = (values[..., 1:2] & 0xFF).astype(np.float32)
    elif kind.startswith("r10g10b10a2"):
        v = values[..., 0]
        masks = [(1 << bits) - 1 for _, bits in PACKED[kind]]
        out = np.stack([(v >> shift) & mask for (shift, _), mask in zip(PACKED[kind], masks)], axis=-1).astype(np.float32)
        if kind == "r10g10b10a2":
            out /= np.array(masks, np.float32)
    elif kind == "r11g11b10":
        v = values[..., 0]
        # Same exponent bias as fp16 and no sign bit: move the mantissa up to fp16's 10 bits
        out = np.stack([half_bits_to_float(((v >> shift) & ((1 << bits) - 1)) << (15 - bits)) for shift, bits in PACKED[kind]], axis=-1)
    elif kind == "r9g9b9e5":
        v = values[..., 0]
        scale = np.exp2(((v >> 27) & 0x1F).astype(np.float32) - 24.0)
        out = np.stack([((v >> s) & 0x1FF).astype(np.float32) * scale for s in (0, 9, 18)], axis=-1)
    else:
        raise ValueError(kind)
    return out


@functools.lru_cache(16)
def code_values(kind, dtype, c=0):
    """The float32 value of every code of a channel, c only matters to the packed kinds"""
    if kind in PACKED:
        shift, bits = PACKED[kind][c]
        return decode((np.arange(1 << bits, dtype=np.uint32) << shift)[:, None], kind)[:, c]
    codes = np.arange(1 << 8 * dtype.itemsize, dtype=f"<u{dtype.itemsize}").view(dtype)
    return decode(codes, "unorm" if kind == "bgra" else kind)


def channel_codes(texels, kind, c):
    """(one channel's integer codes, the float32 value of every code), None for channels above 16 bits"""
    if kind in PACKED:
        shift, bits = PACKED[kind][c]
        return (texels[..., 0] >> shift) & ((1 << bits) - 1), code_values(kind, texels.dtype, c)
    if texels.itemsize <= 2:
        return texels[..., BGRA[c] if kind == "bgra" else c].view(f"<u{texels.itemsize}"), code_values(kind, texels.dtype)
    return None


def channel_count(texels, kind):
    return decode(texels[:1, :1, :1], kind).shape[-1]


def decode_channel(texels, kind, c):
    if coded := channel_codes(texels, kind, c):
        codes, table = coded
        return table[codes]
    return texels[..., c].astype(np.float32, copy=False) if kind in ("float", "uint") else decode(texels, kind)[..., c]


def decoded_channels(texels, kind):
    return (decode_channel(texels, kind, c) for c in range(channel_count(texels, kind)))


def histogram_stats(codes, table):
    """value_stats() from how often each code occurs: exact, without decoding the image"""
    counts = np.zeros(table.size, np.int64)
    for plane in codes:
        for top in range(0, plane.shape[0], 256):  # bincount() widens its input to 64 bits
            counts += np.bincount(plane[top:top + 256].ravel(), minlength=table.size)
    total, nan = int(counts.sum()), int(counts[np.isnan(table)].sum())
    used = np.flatnonzero(np.isfinite(table) & (counts > 0))
    used = used[np.argsort(table[used])]
    values, counts_used = table[used].astype(np.float64), counts[used]
    finite = int(counts_used.sum())
    entry = {"nan": nan, "inf": total - finite - nan, "zero_fraction": float(counts[table == 0].sum() / total)}
    if finite:
        last = np.cumsum(counts_used) - 1  # The sorted position of each value's last occurrence

        def percentile(q):
            position = (finite - 1) * q / 100
            low, high = values[np.searchsorted(last, [int(position), min(int(position) + 1, finite - 1)])]
            return float(low + (high - low) * (position % 1))

        entry.update(min=float(values[0]), max=float(values[-1]), mean=float((values * counts_used).sum() / finite),
                     p1=percentile(1), p50=percentile(50), p99=percentile(99),
                     negative=int(counts_used[values < 0].sum()), above_1=int(counts_used[values > 1].sum()))
    return entry


def texel_stats(texels, kind):
    """channel_stats() of the decoded texels"""
    stats = []
    for c in range(channel_count(texels, kind)):
        coded = channel_codes(texels, kind, c)
        stats.append({"channel": "rgba"[c], **(histogram_stats(*coded) if coded else value_stats(decode_channel(texels, kind, c)))})
    return stats


def value_stats(values, percentiles=True):
    finite_mask = np.isfinite(values)
    finite = values.ravel() if finite_mask.all() else values[finite_mask]
    nan = int(np.isnan(values).sum())
    entry = {"nan": nan, "inf": int(values.size - finite.size) - nan, "zero_fraction": float((values == 0).mean()) if values.size else 0.0}
    if finite.size:
        entry.update(min=float(finite.min()), max=float(finite.max()), mean=float(finite.mean()))
        if percentiles:
            entry.update(zip(("p1", "p50", "p99"), np.percentile(finite, [1, 50, 99]).tolist()))
        entry.update(negative=int((finite < 0).sum()), above_1=int((finite > 1).sum()))
    return entry


def channel_stats(values):
    return [{"channel": "rgba"[c], **value_stats(values[..., c])} for c in range(values.shape[-1])]


def write_png(path, image):
    """[h, w, 3] RGB or [h, w] gray, uint8"""
    height = image.shape[0]
    rows = np.full((height, image[0].size + 1), 2, np.uint8)  # Filter byte 2 (Up): each row minus the one above
    rows[:, 1:] = image.reshape(height, -1)
    rows[1:, 1:] -= rows[:-1, 1:].copy()

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", image.shape[1], height, 8, 2 if image.ndim == 3 else 0, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows, 2)) + chunk(b"IEND", b""))


def preview(texels, meta, kind, fmt, path):
    """Tiles 3D slices side by side. Returns a description of the mapping (the preview is not a colorimetric rendering).
    Works in place: texels may be overwritten."""
    image = np.concatenate(texels[:64], axis=1) if meta["depth"] > 1 else texels[0]
    image = image[::max(1, -(-image.shape[0] // 2048)), ::max(1, -(-image.shape[1] // 2048))]  # Downscale first, the mapping is per pixel
    coded = None
    if kind in PACKED or (kind == "float" and image.dtype.itemsize == 2 and image.shape[-1] == 4):
        # Maps the table of code values instead of the pixels. Codes that don't occur are 0, for the maximum below.
        coded = [channel_codes(image, kind, c) for c in range(3)]
        rgb = np.zeros((max(table.size for _, table in coded), 3), np.float32)
        for c, (codes, table) in enumerate(coded):
            used = np.flatnonzero(np.bincount(codes.ravel(), minlength=table.size))
            rgb[used, c] = table[used]
    else:
        image = decode(image, kind)
        channels = image.shape[-1]
        rgb = image[..., :3] if channels >= 3 else (np.repeat(image[..., :1], 3, -1) if channels == 1 else np.concatenate([image, np.zeros_like(image[..., :1])], -1))
    rgb[~np.isfinite(rgb)] = 0
    if kind in DEPTH_KINDS or kind.startswith("stencil"):
        lo, hi = float(rgb.min()), float(rgb.max())
        rgb = (rgb - lo) / (hi - lo) if hi > lo else rgb * 0
        mapping = f"normalized {lo:.6g}..{hi:.6g}"
    elif kind == "float" or kind in ("r11g11b10", "r9g9b9e5"):
        # Assumes linear light; the Reinhard knee keeps values above 1 visible
        np.maximum(rgb, 0, out=rgb)
        if rgb.max() > 1:
            rgb /= 1 + rgb
        np.power(rgb, 1 / 2.2, out=rgb)
        mapping = "linear assumed, x/(1+x) if above 1, then 1/2.2 power"
    elif fmt in SRGB_IDS:
        mapping = "raw encoded values"
    else:
        mapping = "raw values clipped to 0..1"
    np.clip(rgb, 0, 1, out=rgb)
    rgb *= 255
    rgb += 0.5
    rgb = rgb.astype(np.uint8)
    write_png(path, np.stack([rgb[codes, c] for c, (codes, _) in enumerate(coded)], -1) if coded else rgb)
    return mapping


def region_mask(values, region):
    x, y, w, h = (int(v) for v in region)
    mask = np.zeros(values.shape[1:3], dtype=bool)
    mask[max(y, 0):y + h, max(x, 0):x + w] = True
    return mask


def finite_variance(values):
    finite = values[np.isfinite(values)]
    return float(finite.var()) if finite.size else None


def analyze(values, opts):
    """Measurements used to diagnose SR/render scale issues (black stripes, sub-rect coverage, softness, motion vector noise)."""
    out = {}
    mask = region_mask(values, opts["region"]) if opts.get("region") else None
    if mask is not None:
        out["region_stats"] = channel_stats(values[:, mask])
        out["outside_region_stats"] = channel_stats(values[:, ~mask])
    if opts.get("row_bands"):
        edges = np.linspace(0, values.shape[1], int(opts["row_bands"]) + 1).astype(int)
        bands = []
        for top, bottom in zip(edges[:-1], edges[1:]):
            band = values[:, top:bottom]
            bands.append({"rows": [int(top), int(bottom)], "zero_fraction": float((band == 0).all(-1).mean()),
                          "mean": float(np.nanmean(band[..., :3])) if band.size else None})
        out["row_bands"] = bands
    if opts.get("laplacian"):
        # Plain mean of the first (up to 3) channels in the stored encoding, not a luminance
        rgb_mean = np.nan_to_num(values[0, ..., : min(3, values.shape[-1])].mean(-1))
        lap = rgb_mean[:-2, 1:-1] + rgb_mean[2:, 1:-1] + rgb_mean[1:-1, :-2] + rgb_mean[1:-1, 2:] - 4 * rgb_mean[1:-1, 1:-1]
        result = {"all": finite_variance(lap)}
        if mask is not None:
            inner = mask[1:-1, 1:-1]
            result["region"] = finite_variance(lap[inner]) if inner.any() else None
            result["outside_region"] = finite_variance(lap[~inner]) if (~inner).any() else None
        out["laplacian_variance"] = result
    if opts.get("threshold") is not None:
        magnitude = np.sqrt((values[..., :2] ** 2).sum(-1)) if values.shape[-1] >= 2 else np.abs(values[..., 0])
        above = int((magnitude > float(opts["threshold"])).sum())
        out["above_threshold"] = {"threshold": float(opts["threshold"]), "count": above, "fraction": above / max(magnitude.size, 1)}
    return out


def load_readback(path):
    """(float32 values [slices*depth, height, width, channels], kind) of a .bin readback"""
    texels, kind, _ = load_texels(path)
    return decode(texels, kind), kind


def write_json(path, data, indent=None):
    """Overwrites a file that may be in compress_readbacks(), which nothing can write to: retries for up to 2 s"""
    deadline = time.monotonic() + 2
    while True:
        try:
            with open(path, "w") as f:
                json.dump(data, f, indent=indent)
            return
        except PermissionError:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.02)


def write_meta(result):
    """The .json next to a new .bin readback, for load_readback()"""
    with open(os.path.splitext(result["path"])[0] + ".json", "w") as f:
        json.dump({k: v for k, v in result.items() if k != "ok"}, f, indent=1)


READBACK_EXTENSIONS = (".bin", ".json", ".png")  # The .bin first: one in use keeps its .json


def discard_readback(path):
    for extension in READBACK_EXTENSIONS:
        if os.path.lexists(os.path.splitext(path)[0] + extension):
            os.remove(os.path.splitext(path)[0] + extension)


def postprocess_resource(result, opts):
    path = result["path"]
    write_meta(result)
    try:
        texels, kind, fmt = load_texels(path, result)
        result["decoded_as"] = kind
        result["stats"] = texel_stats(texels, kind)
        if any(opts.get(k) is not None for k in ANALYSIS if k != "preview"):
            result.update(analyze(decode(texels, kind), opts))
        if opts.get("preview", True):
            png = os.path.splitext(path)[0] + ".png"
            result["preview_mapping"] = preview(texels, result, kind, fmt, png)
            result["preview"] = png
    except ValueError as e:
        result["decode_error"] = str(e)


def crop(values, rect):
    if not rect:
        return values
    x, y, w, h = (int(v) for v in rect)
    return values[:, max(y, 0):y + h, max(x, 0):x + w]


def resize_bilinear(values, height, width):
    """[planes, h, w, c] -> [planes, height, width, c], texel centers aligned and edges clamped, like a GPU bilinear stretch."""
    def taps(source, target):
        position = np.clip((np.arange(target) + 0.5) * source / target - 0.5, 0, source - 1)
        low = np.floor(position).astype(int)
        return low, np.minimum(low + 1, source - 1), (position - low).astype(np.float32)

    y0, y1, fy = taps(values.shape[1], height)
    x0, x1, fx = taps(values.shape[2], width)
    fy, fx = fy[None, :, None, None], fx[None, None, :, None]
    rows = values[:, y0] * (1 - fy) + values[:, y1] * fy
    return rows[:, :, x0] * (1 - fx) + rows[:, :, x1] * fx


def plain_mean(values):
    """First plane, mean of the first (up to 3) channels in the stored encoding: not a luminance."""
    return values[0, ..., : min(3, values.shape[-1])].mean(-1)


def image_metrics(values, metrics):
    mean = plain_mean(values)
    finite = mean[np.isfinite(mean)]
    out = {}
    for metric in metrics:
        if metric == "mean":
            out["mean"] = float(finite.mean()) if finite.size else None
        elif metric.startswith("below:"):
            out[metric] = float((finite < float(metric[len("below:"):])).mean()) if finite.size else None
        elif metric == "detail":
            # What a lower resolution loses (e.g. AO contact detail): |x - its 2x2 box average|
            h, w = mean.shape[0] // 2 * 2, mean.shape[1] // 2 * 2
            even = np.nan_to_num(mean[:h, :w])
            box = even.reshape(h // 2, 2, w // 2, 2).mean((1, 3))
            out["detail"] = float(np.abs(even - box.repeat(2, 0).repeat(2, 1)).mean()) if box.size else None
    return out


FLIP_PPD = 67.0  # FLIP's default pixels per degree (~0.7 m from a 24" 4K monitor); fixed so scores stay comparable


def flip_metric(va, vb, hdr, png=None):
    """FLIP of b against the reference a on the first plane's RGB, NVIDIA's perceptual difference: HDR-FLIP on linear values (negatives
    clipped) for float formats, LDR-FLIP on [0, 1] values taken as sRGB encoded otherwise. Writes the error map to png if given."""
    try:
        import flip_evaluator as F
    except ImportError:
        return {"error": f"flip-evaluator missing: {sys.executable} -m pip install flip-evaluator"}
    if va.shape[-1] < 3:
        return {"error": "FLIP needs 3 channels"}
    upper = np.inf if hdr else 1.0
    error_map, mean, _ = F.evaluate(np.ascontiguousarray(np.clip(np.nan_to_num(va[0, ..., :3]), 0.0, upper), np.float32),
                                    np.ascontiguousarray(np.clip(np.nan_to_num(vb[0, ..., :3]), 0.0, upper), np.float32), "HDR" if hdr else "LDR",
                                    applyMagma=False, parameters={"ppd": FLIP_PPD})
    error_map = np.asarray(error_map).reshape(va.shape[1], va.shape[2])
    result = {"mean_x100": 100.0 * float(mean), "p99_x100": 100.0 * float(np.percentile(error_map, 99)), "mode": "HDR" if hdr else "LDR", "ppd": FLIP_PPD}
    if png:
        write_png(png, (np.clip(error_map, 0, 1) * 255 + 0.5).astype(np.uint8))
        result.update(map_png=png, map_png_mapping="FLIP error 0..1 -> black..white")
    return result


def compare(a, b, region=None, rect_a=None, rect_b=None, metrics=None, png_dir=None, pngs=True, percentiles=True):
    metrics = list(metrics or [])
    unknown = [m for m in metrics if m not in ("mean", "detail", "correlation", "flip") and not re.fullmatch(r"below:-?[0-9.eE+-]+", m)]
    if unknown:
        return {"ok": False, "error": f"Unknown metrics {unknown}, use mean, below:<t>, detail, correlation, flip"}
    (va, kind_a, _), (vb, kind_b, _) = load_texels(a), load_texels(b)  # Stored texels, decoded one channel at a time
    va, vb = crop(va, rect_a), crop(vb, rect_b)
    hdr = kind_a == kind_b == "float"
    resampled = None
    if va.shape[:3] != vb.shape[:3]:
        if not (rect_a or rect_b) or va.shape[0] != vb.shape[0] or 0 in va.shape[1:3] or 0 in vb.shape[1:3]:
            return {"ok": False, "error": f"Different sizes: {list(va.shape[:3])} vs {list(vb.shape[:3])} (planes, height, width); "
                                          "pass rect_a/rect_b to compare a sub-rect, the smaller is then stretched to the bigger"}
        va, vb, kind_a, kind_b = decode(va, kind_a), decode(vb, kind_b), "float", "float"
        if va.shape[1] * va.shape[2] < vb.shape[1] * vb.shape[2]:
            va, resampled = resize_bilinear(va, *vb.shape[1:3]), "a"
        else:
            vb, resampled = resize_bilinear(vb, *va.shape[1:3]), "b"
    channels = min(channel_count(va, kind_a), channel_count(vb, kind_b))
    result = {"ok": True, "stats": [], "differing_pixels": 0, "nan_mismatch": 0}
    pixel_diff, biggest = np.zeros(va.shape[:3], np.float32), []
    masks = {}
    if region:
        mask = region_mask(va, region)
        masks = {"region_stats": mask, "outside_region_stats": ~mask}
    for c in range(channels):
        diff = np.empty_like(pixel_diff)
        for plane in range(diff.shape[0]):
            for first in range(0, diff.shape[1], 256):
                rows = np.s_[plane:plane + 1, first:first + 256]
                ca, cb = decode_channel(va[rows], kind_a, c), decode_channel(vb[rows], kind_b, c)
                with np.errstate(invalid="ignore", over="ignore"):
                    difference = ca - cb
                    if not np.isfinite(difference).all():
                        result["nan_mismatch"] += int((np.isnan(ca) != np.isnan(cb)).sum())
                        difference = np.nan_to_num(ca) - np.nan_to_num(cb)
                np.abs(difference, out=diff[rows])
        np.maximum(pixel_diff, diff, out=pixel_diff)
        at = int(np.argmax(diff))
        biggest.append((float(diff.flat[at]), at, c))
        result["stats"].append({"channel": "rgba"[c], **value_stats(diff, percentiles)})
        for key, mask in masks.items():
            result.setdefault(key, []).append({"channel": "rgba"[c], **value_stats(diff[:, mask])})
    result["differing_pixels"] = int((pixel_diff > 1e-6).sum())
    value, at, channel = min(biggest, key=lambda b: (-b[0], b[1]))  # Of equals the first pixel, then the first channel
    plane, y, x = (int(v) for v in np.unravel_index(at, pixel_diff.shape))

    def pixel(texels, kind):
        return decode(texels[plane:plane + 1, y:y + 1, x:x + 1], kind)[0, 0, 0, :channels].tolist()

    result["max"] = {"value": value, "x": x, "y": y, "plane": plane, "channel": channel, "a": pixel(va, kind_a), "b": pixel(vb, kind_b)}
    if resampled:
        result["resampled"] = resampled
        result["size"] = list(va.shape[1:3])
    png_dir = png_dir or os.path.dirname(a)
    png_name = f"{os.path.splitext(os.path.basename(a))[0]}_vs_{os.path.splitext(os.path.basename(b))[0]}.png"
    if metrics:
        va, vb = decode(va, kind_a)[..., :channels], decode(vb, kind_b)[..., :channels]
        image_metric_names = [m for m in metrics if m not in ("correlation", "flip")]
        result["metrics"] = {"a": image_metrics(va, image_metric_names), "b": image_metrics(vb, image_metric_names)}
        if "correlation" in metrics:
            ma, mb = plain_mean(va), plain_mean(vb)
            finite = np.isfinite(ma) & np.isfinite(mb)
            ma, mb = ma[finite], mb[finite]
            result["metrics"]["correlation"] = float(np.corrcoef(ma, mb)[0, 1]) if ma.size > 1 and ma.std() > 0 and mb.std() > 0 else None
        if "flip" in metrics:
            result["metrics"]["flip"] = flip_metric(va, vb, hdr, os.path.join(png_dir, "flip_" + png_name) if pngs else None)
    if pngs:
        peak = float(pixel_diff[0].max())
        gray = (np.clip(pixel_diff[0] / peak, 0, 1) * 255 + 0.5).astype(np.uint8) if peak > 0 else np.zeros(pixel_diff.shape[1:], np.uint8)
        result["diff_png"] = os.path.join(png_dir, "diff_" + png_name)
        write_png(result["diff_png"], gray)
        result["diff_png_mapping"] = f"max channel abs diff, 0..{peak:.6g} -> black..white"
    return result


REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE_ROOT = os.environ.get("LUMA_BASELINES") or os.path.join(REPO, "_tools", "baselines")
REPLAY_ROOT = os.environ.get("LUMA_REPLAY_CASES") or os.path.join(REPO, "_tools", "replay", "cases")
NAME_RE = r"\w[\w.-]*"  # Starts with a letter or digit, so "." and ".." can't climb out of the roots below
CASE_RE = NAME_RE + r"(/" + NAME_RE + r")*"  # <game>/<scene>: a folder path under the roots above


def golden(path, case, backend, accept=False, max_flip=None):
    if not re.fullmatch(CASE_RE, case) or not re.fullmatch(NAME_RE, backend):
        return {"ok": False, "error": "case is <game>/<scene> and backend one name, letters, digits, . _ -"}
    base = os.path.join(BASELINE_ROOT, *case.split("/"), backend)
    golden_json = base + ".golden.json"
    settings = {}
    if os.path.exists(golden_json):
        with open(golden_json) as f:
            settings = json.load(f)
    if accept:
        os.makedirs(os.path.dirname(base), exist_ok=True)
        shutil.copyfile(path, base + ".bin")
        shutil.copyfile(os.path.splitext(path)[0] + ".json", base + ".json")
        settings = {"max_flip": float(max_flip if max_flip is not None else settings.get("max_flip", 1.0)), "source": os.path.abspath(path),
                    "accepted": time.strftime("%Y-%m-%d %H:%M:%S")}
        with open(golden_json, "w") as f:
            json.dump(settings, f, indent=1)
        return {"ok": True, "accepted": base + ".bin", **settings}
    if not os.path.exists(base + ".bin"):
        return {"ok": False, "error": f"No baseline {base}.bin: look at the readback, then accept=true"}
    out_dir = os.path.join(READBACK_ROOT, "golden")
    os.makedirs(out_dir, exist_ok=True)
    result = compare(base + ".bin", path, metrics=["flip"], png_dir=out_dir)
    if not result.get("ok"):
        return result
    flip = result["metrics"]["flip"]
    if "error" in flip:
        return {"ok": False, "error": flip["error"]}
    max_flip = settings.get("max_flip", 1.0)
    passed = flip["mean_x100"] <= max_flip
    if passed:  # Images only on a mismatch
        for png in (flip["map_png"], result["diff_png"]):
            os.remove(png)
    return {"ok": True, "pass": passed, "flip": {k: flip[k] for k in ("mean_x100", "p99_x100", "mode")}, "max_flip": max_flip,
            "baseline": base + ".bin", "max_diff": result["max"], **({} if passed else {"flip_png": flip["map_png"], "diff_png": result["diff_png"]})}


def replay_refusals(entry):
    """Why a trace entry's pass can't be replayed offline (empty: it can)"""
    blended = [rt["slot"] for rt in entry.get("rtvs", []) if "blend" in rt]
    depth = entry.get("depth_stencil", {})
    # Without a DSV bound nothing is tested, whatever the (default when unbound) state says
    depth_tested = "dsv" in entry and (depth.get("depth_enable") or depth.get("stencil_enable"))
    # Vulkan always has a scissor: one that covers the target cuts nothing
    size = (entry.get("rtvs") or [{}])[0].get("view_size") or [0, 0]
    rect = (entry.get("scissor_rects") or [[]])[0]
    covers = size[0] > 0 and len(rect) == 4 and rect[0] <= 0 and rect[1] <= 0 and rect[2] >= size[0] and rect[3] >= size[1]
    spaces = sorted({b["space"] for key in ("cbs", "srvs", "samplers") for b in entry.get(key, []) if b.get("space")})
    return ([f"register spaces {spaces}"] if spaces else []) + \
           ([f"blending on rt {blended} (the target's previous content isn't captured)"] if blended else []) + \
           (["depth/stencil test"] if depth_tested else []) + \
           (["scissor"] if entry.get("rasterizer", {}).get("scissor_enable") and not covers else []) + \
           (["UAVs"] if entry.get("uavs") else [])


def capture_pass(common, index, case, max_flip=None, overwrite=False):
    """Saves what one full screen PS pass read and wrote (SRVs, cbuffers, samplers, render targets, the compile defines) as an offline
    replay case (an offline replayer runs the current HLSL on it), all from one frame."""
    if not re.fullmatch(CASE_RE, case):
        return {"ok": False, "error": "case is <game>/<scene>, letters, digits, . _ -"}
    entry = backend.call("trace_get", {"index": index, **common})
    if not entry.get("ok"):
        return entry
    shader = entry.get("custom_shader", {})
    entry["cbs"] = [cb for cb in entry.get("cbs", []) if cb.get("stage", "PS") == "PS"]  # Luma 2 lists every stage's
    if entry.get("stage") != "PS" or not shader.get("is_hlsl"):
        return {"ok": False, "error": "Only replaced pixel shader passes with an .hlsl replacement replay"}
    unsupported = replay_refusals(entry)
    if unsupported:
        return {"ok": False, "error": "Not replayable: " + ", ".join(unsupported)}
    shader_path = os.path.abspath(shader["file"])
    if not shader_path.lower().startswith(REPO.lower() + os.sep):
        return {"ok": False, "error": f"{shader_path} isn't in this checkout (a Development build loads the repo's Shaders folder)"}
    settings = backend.call("get_settings", {**common})
    if "compile_defines" not in settings:
        return {"ok": False, "error": "This build doesn't report compile_defines: rebuild the addon (Development)"}
    if any("filter_id" not in s for s in entry.get("samplers", [])):
        return {"ok": False, "error": "This build doesn't report sampler ids: rebuild the addon (Development)"}

    out = os.path.join(REPLAY_ROOT, *case.split("/"))
    os.makedirs(out, exist_ok=True)
    if os.listdir(out) and not overwrite:
        return {"ok": False, "error": f"{out} already holds a case: pick another name, or overwrite=true to replace it"}
    for name in os.listdir(out):
        os.remove(os.path.join(out, name))

    views = [(view, bound["slot"]) for view, key in (("rtv", "rtvs"), ("srv", "srvs"), ("cb", "cbs")) for bound in entry.get(key, [])]
    answer = backend.call("read_pass", {"index": index, "reads": [f"{view}:{slot}" for view, slot in views], **common})
    if not answer.get("ok"):
        return answer
    results = {r["read"]: r for r in answer["reads"]}

    def read(view, slot):
        result = results[f"{view}:{slot}"]
        if "error" in result:
            raise RuntimeError(f"{view} {slot}: {result['error']}")
        if view == "cb":
            return result
        path = result["path"]
        with open(path, "rb") as f:
            data = f.read()
        discard_readback(path)
        return data, {k: result[k] for k in ("format_id", "view_format_id", "width", "rows", "row_pitch", "slices", "depth", "height") if k in result}

    record = {"game": backend.call("status", {**common}).get("game"), "hash": entry.get("hash"), "shader": os.path.relpath(shader_path, REPO).replace("\\", "/"),
              "defines": {**settings["compile_defines"], **shader.get("defines", {})}, "viewport": entry["viewport0"], "max_flip": float(max_flip if max_flip is not None else 1.0),
              "captured": time.strftime("%Y-%m-%d %H:%M:%S"), "srvs": [], "cbs": [], "samplers": [], "rts": []}
    if shader.get("include_dirs"):  # Luma 2's includes are relative to its shader roots
        record["include_dirs"] = [os.path.relpath(d, REPO).replace("\\", "/") for d in shader["include_dirs"]]
    try:
        for view, views, prefix in (("rtv", "rtvs", "rt"), ("srv", "srvs", "srv")):
            for bound in entry.get(views, []):
                data, meta = read(view, bound["slot"])
                name = f"{prefix}{bound['slot']}.bin.z"
                with open(os.path.join(out, name), "wb") as f:
                    f.write(zlib.compress(data, 1))  # Level 1: several times faster than 6 on 66 MB 4K targets, a little bigger
                record[prefix + "s"].append({"slot": bound["slot"], "file": name, **meta})
        for cb in entry.get("cbs", []):
            result = read("cb", cb["slot"])
            uints = dword_views(result["hex_dwords"])[1]
            with open(os.path.join(out, f"cb{cb['slot']}.bin"), "wb") as f:
                f.write(struct.pack(f"<{len(uints)}I", *uints))
            whole = result.get("bound_range_only", False)  # Luma 2: the file starts at the bound range
            record["cbs"].append({"slot": cb["slot"], "file": f"cb{cb['slot']}.bin", "first_constant": 0 if whole else result.get("first_constant", 0),
                                  "num_constants": 0 if whole else result.get("num_constants", 0)})
        record["samplers"] = [{"slot": s["slot"], "filter": s["filter_id"], "address": s["address_ids"], "mip_lod_bias": s["mip_lod_bias"]}
                              for s in entry.get("samplers", [])]
    except RuntimeError as e:
        for result in results.values():
            if "path" in result:
                discard_readback(result["path"])
        return {"ok": False, "error": f"capture failed: {e}"}
    with open(os.path.join(out, "case.json"), "w") as f:
        json.dump(record, f, indent=1)
    size = sum(os.path.getsize(os.path.join(out, n)) for n in os.listdir(out))
    return {"ok": True, "case": out, "bytes": size, "srvs": len(record["srvs"]), "cbs": len(record["cbs"]), "rts": len(record["rts"]), "frame": answer["frame"]}


def parse_rows(spec):
    rows = set()
    for part in str(spec).split(","):
        if "-" in part:
            lo, hi = part.split("-", 1)
            rows.update(range(int(lo), int(hi) + 1))
        elif part.strip():
            rows.add(int(part))
    return rows


def dword_views(hex_string):
    # The backend prints each dword as "{:08X}", most significant byte first
    dwords = bytes.fromhex(hex_string)
    count = len(dwords) // 4
    return struct.unpack(f">{count}f", dwords[: count * 4]), struct.unpack(f">{count}I", dwords[: count * 4])


def format_row(floats, uints, row):
    i = row * 4
    return " ".join(f"{v:.6g}" for v in floats[i:i + 4]) + " | " + " ".join(f"0x{u:08X}" for u in uints[i:i + 4])


def postprocess_cbuffer(result, rows_spec):
    if "commands" in result:  # An ExecuteIndirect()'s commands, already decoded
        return
    if "series" in result:
        frames = []
        for entry in result.pop("series"):
            frame, hex_string = entry.split(":", 1)
            frames.append((int(frame),) + dword_views(hex_string))
        row_count = (min(len(f[2]) for f in frames) + 3) // 4  # D3D12 root constants can end mid row
        changing = [r for r in range(row_count) if len({f[2][r * 4:r * 4 + 4] for f in frames}) > 1]
        shown = sorted(parse_rows(rows_spec)) if rows_spec else changing[:32]
        result["frames"] = len(frames)
        result["changing_rows"] = changing
        result["rows"] = [f"f{frame} c{r}: {format_row(floats, uints, r)}" for frame, floats, uints in frames for r in shown if r < row_count]
        result.pop("series_format", None)
        return
    floats, uints = dword_views(result.pop("hex_dwords"))
    first = result.get("first_constant", 0)
    row_count = (len(floats) + 3) // 4
    if result.pop("bound_range_only", False):  # Luma 2: c0 is the first bound row, 1.0 sends the whole buffer
        first = 0
    last = first + result["num_constants"] if result.get("num_constants") else row_count
    result["rows"] = [f"c{r}: {format_row(floats, uints, r)}" + ("" if first <= r < last else " (outside bound range)") for r in range(row_count)]


READBACK_ROOT = os.path.join(tempfile.gettempdir(), "luma-mcp")
READBACK_CAP_BYTES = 4 << 30  # On disk, after compression
READBACK_MIN_AGE_S = 6 * 3600  # Never deleted before that, even over the cap
PRUNE_INTERVAL_S = 600
READBACK_NAME = re.compile(r".+_p\d+_f\d+\.bin")  # "ReadbackPath()" of the backend


def size_on_disk(path):
    """What a file really takes on NTFS, compressed or not"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetCompressedFileSizeW.restype = ctypes.c_uint32
    high = ctypes.c_uint32()
    ctypes.set_last_error(0)
    low = kernel32.GetCompressedFileSizeW(ctypes.c_wchar_p(path), ctypes.byref(high))
    if low == 0xFFFFFFFF and ctypes.get_last_error():
        raise ctypes.WinError(ctypes.get_last_error())
    return high.value << 32 | low


def prune_readbacks(root, cap_bytes, min_age_s):
    """Deletes the oldest readbacks (.bin with its .json and .png) until they fit in cap_bytes. Returns (deleted, bytes left)."""
    readbacks, total = [], 0
    for folder, subfolders, files in os.walk(root):  # Doesn't enter links or junctions
        if folder == root:
            subfolders[:] = [s for s in subfolders if s not in ("traces", "golden", "sweeps")]
        for name in files:
            if not READBACK_NAME.fullmatch(name):
                continue
            stem = os.path.join(folder, name[:-len(".bin")])
            size, modified = 0, 0
            for extension in READBACK_EXTENSIONS:
                try:
                    size += size_on_disk(stem + extension)
                    modified = max(modified, os.path.getmtime(stem + extension))
                except OSError:
                    continue
            readbacks.append((modified, size, stem))
            total += size
    deleted, newest = 0, time.time() - min_age_s
    for modified, size, stem in sorted(readbacks):
        if total <= cap_bytes or modified > newest:
            break
        try:
            discard_readback(stem + ".bin")
        except OSError:
            continue  # In use, or another session's bridge deleted it
        total -= size
        deleted += 1
    return deleted, total


COMPRESS_MIN_AGE_S = 60  # Not while the file may still be written
compress_tried = set()  # (path, modification time), once each: some files don't get smaller, or are on a volume without this compression


def compress_readbacks(root):
    """NTFS LZX compression of the .bin and .json files: any program still reads them as before. PNGs already are compressed."""
    for folder, _, files in os.walk(root):
        for path in (os.path.join(folder, name) for name in files if name.endswith((".bin", ".json"))):
            try:
                stat = os.stat(path)
                if (path, stat.st_mtime) in compress_tried or stat.st_size <= 4096 or time.time() - stat.st_mtime < COMPRESS_MIN_AGE_S or size_on_disk(path) < stat.st_size:
                    continue
                open(path, "rb").close()  # Fails if another program holds it: tried again the next time
                compress_tried.add((path, stat.st_mtime))
                subprocess.run([os.path.join(os.environ["SystemRoot"], "System32", "compact.exe"), "/c", "/exe:lzx", "/q", path],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               creationflags=subprocess.IDLE_PRIORITY_CLASS | subprocess.CREATE_NO_WINDOW)
            except OSError:
                continue  # In use, or deleted in the meantime


background_maintenance = None


def maintain_readbacks():
    """Prunes, then compresses, in the background"""
    global background_maintenance
    if background_maintenance and background_maintenance.is_alive():
        return

    def run():
        deleted, left = prune_readbacks(READBACK_ROOT, READBACK_CAP_BYTES, READBACK_MIN_AGE_S)
        if deleted:
            print(f"Deleted {deleted} old readbacks from {READBACK_ROOT}, {left / (1 << 30):.1f} GB left", file=sys.stderr, flush=True)
        compress_readbacks(READBACK_ROOT)

    background_maintenance = threading.Thread(target=run, daemon=True)
    background_maintenance.start()


TRACE_DIR = os.path.join(READBACK_ROOT, "traces")


def trace_path(name):
    return os.path.join(TRACE_DIR, re.sub(r"[^\w.-]", "_", name) + ".json")


def save_trace(name, pid):
    entries, offset, page = [], 0, 5000
    while True:
        # Explicit filters (the dev UI's defaults), so a saved trace's meaning doesn't follow backend default changes
        result = backend.call("trace_list", {"pid": pid, "offset": offset, "limit": page, "include_vs": False, "include_bindings": False, "include_buffer_writes": False})
        if not result.get("ok"):
            raise RuntimeError(result.get("error", "trace_list failed"))
        entries += result["entries"]
        offset += result["returned"]
        if result["returned"] < page:
            break
    os.makedirs(TRACE_DIR, exist_ok=True)
    write_json(trace_path(name), entries)
    return trace_path(name)


def entry_key(entry):
    return tuple(entry.get(k) for k in ("type", "stage", "hash", "rt0", "name", "note", "copy_kind"))


def run_length(entries):
    """Consecutive entries with the same key as (key, count) runs, plus each run's first entry index (and the total at the end)."""
    runs, starts = [], []
    for i, entry in enumerate(entries):
        key = entry_key(entry)
        if runs and runs[-1][0] == key:
            runs[-1][1] += 1
        else:
            runs.append([key, 1])
            starts.append(i)
    starts.append(len(entries))
    return [tuple(run) for run in runs], starts


def trace_diff(a, b, max_blocks):
    traces = []
    for name in (a, b):
        with open(trace_path(name)) as f:
            traces.append(json.load(f))
    ta, tb = traces
    # Scenes repeat the same draw thousands of times in a row, which makes a per entry diff quadratic: diff the runs instead
    # (a run whose count changed shows up as a replaced block)
    (runs_a, starts_a), (runs_b, starts_b) = run_length(ta), run_length(tb)
    matcher = difflib.SequenceMatcher(None, runs_a, runs_b, autojunk=False)
    blocks = [{"tag": tag, "a": [starts_a[i1], starts_a[i2]], "b": [starts_b[j1], starts_b[j2]],
               "a_entries": ta[starts_a[i1]:min(starts_a[i2], starts_a[i1] + 4)], "b_entries": tb[starts_b[j1]:min(starts_b[j2], starts_b[j1] + 4)]}
              for tag, i1, i2, j1, j2 in matcher.get_opcodes() if tag != "equal"]
    counts = [collections.Counter(e["hash"] for e in t if "hash" in e) for t in traces]
    changes = sorted(((h, counts[0][h], counts[1][h]) for h in counts[0].keys() | counts[1].keys() if counts[0][h] != counts[1][h]),
                     key=lambda c: -abs(c[1] - c[2]))
    return {"ok": True, "a_entries": len(ta), "b_entries": len(tb), "run_similarity": matcher.ratio(), "blocks_total": len(blocks),
            "blocks": blocks[:max_blocks], "note": "Indices are positions in the stored (filtered) lists; each entry keeps its capture 'index'",
            "hash_count_changes": [{"hash": h, "a": ca, "b": cb} for h, ca, cb in changes[:100]]}


LOG_PATHS = {}  # Game pid -> its log
LOG_TAIL_BYTES = 4 << 20


def find_log(pid):
    status = backend.call("status", {"pid": pid})
    if not status.get("ok"):
        raise RuntimeError(status.get("error", "status failed"))
    if status.get("luma") == 2:  # Its own log
        path = status.get("log_path")
        if not path or not os.path.isfile(path):
            raise RuntimeError(f"No Luma.log at {path}, pass log_path")
        LOG_PATHS[status["pid"]] = path
        return path
    folder = os.path.dirname(status["exe_path"])
    path = os.path.join(folder, "ReShade.log")
    if not os.path.isfile(path):
        path = None
        for candidate in sorted(glob.glob(os.path.join(folder, "*.log"))):
            with open(candidate, "rb") as f:
                if b"ReShade" in f.read(4096):
                    path = candidate
                    break
    if not path:
        raise RuntimeError(f"No ReShade log next to {status['exe_path']} (a custom [INSTALL] BasePath?), pass log_path")
    LOG_PATHS[status["pid"]] = path
    return path


def tail_log(args):
    path = args.get("log_path") or LOG_PATHS.get(args.get("pid") or backend.pid) or find_log(args.get("pid"))
    size = os.path.getsize(path)
    with open(path, "rb") as f:
        f.seek(max(0, size - LOG_TAIL_BYTES))
        lines = f.read().decode("utf-8", errors="replace").splitlines()
    if size > LOG_TAIL_BYTES:
        lines = lines[1:]  # The first one is cut
    if args.get("pattern"):
        pattern = re.compile(args["pattern"])
        lines = [line for line in lines if pattern.search(line)]
    return {"ok": True, "path": path, "lines": lines[-int(args.get("lines") or 200):]}


LUMA2_TOOLS = {"debug_draw", "fg_state", "dump_stats", "patch_state", "set_recipe", "reload_patches", "profile", "hitch_list", "hitch_get"}


def explain_unknown_tool(name, error):
    """The error of a build that doesn't know a tool, with why. The two builds word theirs differently."""
    if error.startswith("Unknown tool"):  # Luma 1.0
        if name in LUMA2_TOOLS:
            return f"luma_{name} is a Luma 2 tool, and this game runs Luma 1.0"
    elif not error.startswith("unknown tool"):  # Luma 2
        return error
    return f"{error}: the running build is older than this bridge, rebuild it (Development) and restart the game"


class Backend:
    def __init__(self):
        self.pipe = None
        self.pid = None
        # Written by the stdin thread, for the request the main thread runs
        self.cancelled = False
        self.shielded = False  # See shield()
        self.wake = threading.Event()

    def cancel(self):
        """Ends the running call from another thread. The game drops its job when the pipe closes."""
        self.cancelled = True
        if not self.shielded:
            self.wake.set()

    @contextlib.contextmanager
    def shield(self):
        """Restoring the game's state, which a cancelled call still does"""
        self.shielded = True
        try:
            yield
        finally:
            self.shielded = False

    def raise_if_cancelled(self):
        if self.cancelled and not self.shielded:
            raise RuntimeError("Cancelled")

    @staticmethod
    def list_pids():
        try:
            return sorted(int(n[len(PIPE_PREFIX):]) for n in os.listdir(PIPE_DIR) if n.startswith(PIPE_PREFIX) and n[len(PIPE_PREFIX):].isdigit())
        except OSError:
            return []

    def close(self):
        if self.pipe:
            try:
                self.pipe.close()
            except OSError:
                pass
        self.pipe, self.pid = None, None

    def connect(self, pid):
        if self.pipe and pid in (None, self.pid):
            return  # A dead pipe fails the next write or read, and "call" reconnects
        self.close()
        if pid is None:
            pids = self.list_pids()
            if not pids:
                raise RuntimeError("No Luma game with the dev MCP pipe is running (needs a Development build that has presented a frame)")
            if len(pids) > 1:
                raise RuntimeError(f"Several Luma games are running (pids {pids}), pass 'pid'")
            pid = pids[0]
        # The listening instance is briefly missing or busy while the backend hands the previous one to its client
        for _ in range(20):
            try:
                self.pipe = open(f"{PIPE_DIR}{PIPE_PREFIX}{pid}", "r+b", buffering=0)
                self.pid = pid
                return
            except FileNotFoundError:
                time.sleep(0.1)
            except OSError as e:
                if getattr(e, "winerror", None) != 231:  # ERROR_PIPE_BUSY
                    raise RuntimeError(f"Could not open the pipe of pid {pid}: {e}")
                time.sleep(0.1)
        raise RuntimeError(f"The pipe of pid {pid} did not come back (a build older than the multi client backend serves one client at a time)")

    @staticmethod
    def read_exact(pipe, size):
        data = bytearray()
        while len(data) < size:
            chunk = pipe.read(size - len(data))
            if not chunk:
                raise OSError("pipe closed")
            data += chunk
        return bytes(data)

    def exchange(self, payload, wait_s):
        # A game suspended in a debugger freezes its pipe thread too (no backend timeout): read on a worker, drop the connection after "wait_s"
        pipe, reply = self.pipe, {}
        wake = self.wake = threading.Event()
        self.raise_if_cancelled()  # After "wake" is replaced: a cancel sets the new one or is seen here

        def run():
            try:
                pipe.write(struct.pack("<I", len(payload)) + payload)
                reply["data"] = self.read_exact(pipe, struct.unpack("<I", self.read_exact(pipe, 4))[0])
            except OSError as e:
                reply["error"] = e
            finally:
                if pipe is not self.pipe:  # Abandoned
                    pipe.close()
                wake.set()

        worker = threading.Thread(target=run, daemon=True)
        worker.start()
        wake.wait(wait_s)
        if not reply:
            # ponytail: the 5 s margin also covers the backend writing the readback files (a huge sr_capture on a slow disk can exceed it:
            # raise it, or send progress notifications)
            self.pipe, self.pid = None, None
            self.abandon(worker)
            self.raise_if_cancelled()
            raise RuntimeError(f"The game did not answer within {wait_s:.0f} s (suspended in a debugger, or its pipe thread is stuck), dropped the connection")
        self.raise_if_cancelled()
        if "error" in reply:
            raise reply["error"]
        return json.loads(reply["data"].decode("utf-8", errors="replace"))

    @staticmethod
    def abandon(worker):
        """Unblocks the worker's pipe read, so it closes the pipe itself: CloseHandle from here could hang on that read."""
        kernel32 = ctypes.WinDLL("kernel32")
        kernel32.OpenThread.restype = ctypes.c_void_p
        thread = ctypes.c_void_p(kernel32.OpenThread(1, False, worker.native_id))  # THREAD_TERMINATE
        for _ in range(40):  # Repeated: the worker may not have entered the read yet
            kernel32.CancelSynchronousIo(thread)
            worker.join(0.05)
            if not worker.is_alive():
                break
        if thread:
            kernel32.CloseHandle(thread)

    def call(self, name, args):
        pid = args.pop("pid", None)
        def text(value):
            return ",".join(map(str, value)) if isinstance(value, list) else str(int(value) if isinstance(value, bool) else value)

        lines = [name] + [f"{k}={text(v)}" for k, v in args.items() if v is not None]
        payload = "\n".join(lines).encode()
        # The backend's job timeout, plus a margin for it to answer
        timeout_ms = args.get("timeout_ms")
        wait_s = min(max(TIMEOUT_MS if timeout_ms is None else int(timeout_ms), TIMEOUT_MS_RANGE[0]), TIMEOUT_MS_RANGE[1]) / 1000 + 5
        for attempt in range(2):
            self.connect(pid)
            try:
                result = self.exchange(payload, wait_s)
                if "error" in result:
                    result["error"] = explain_unknown_tool(name, str(result["error"]))
                return result
            except OSError:
                # The game restarted or closed, retry once on a fresh connection
                self.close()
                if attempt:
                    raise RuntimeError("Lost the connection to the game")


backend = Backend()


def game_call(tool_name, args):
    result = backend.call(tool_name, dict(args))
    if not result.get("ok"):
        raise RuntimeError(f"{tool_name}: {result.get('error')}")
    return result


def knob_text(knob):
    """A dev value's current value as set_dev_value parses it"""
    return ("1" if knob["value"] else "0") if knob["kind"] == "toggle" else repr(knob["value"])


def read_dev_values(common, name_filter=None):
    values = game_call("dev_values", {"filter": name_filter, **common})["values"]
    if values and not isinstance(values[0], dict):
        raise RuntimeError("This Luma 2 build only has the ten unnamed dev sliders: rebuild it (Development) and restart the game")
    return values


def has_compilation_errors(status):
    return bool(status.get("has_compilation_errors") or status.get("shaders", {}).get("has_compilation_errors"))


def dev_value_text(common, name):
    """The knob's current value as set_dev_value parses it, to restore it after an A/B or a perf run. Pins "common" to the game that has it."""
    values = read_dev_values(common, name)
    common["pid"] = backend.pid
    match = next((v for v in values if v["name"] == name), None)
    if match is None or match["kind"] not in ("toggle", "float", "int"):
        raise RuntimeError(f"{name} is not a toggle, float or int dev value (see luma_dev_values)")
    return knob_text(match)


def set_dev_value(common, name, value):
    game_call("set_dev_value", {"name": name, "value": value if isinstance(value, str) else json.dumps(value), **common})


RESTORE_WAIT_S = 60


def restore_dev_value(common, name, value):
    """Retried while the game doesn't answer (a stall, a loading screen), so a cancel can take RESTORE_WAIT_S"""
    deadline = time.monotonic() + RESTORE_WAIT_S
    with backend.shield():
        while True:
            try:
                return set_dev_value({**common, "timeout_ms": 5000}, name, value)
            except RuntimeError:
                if time.monotonic() >= deadline or common["pid"] not in backend.list_pids():
                    raise
                time.sleep(0.2)


def settled_read(common, read_args, frames):
    """A readback after some frames, which load_readback() and compare() take"""
    game_call("wait_frames", {"frames": frames, **common})
    read = game_call("read_resource", {**read_args, **common})
    write_meta(read)
    return read


def pair_mean_diff(result):
    return float(np.mean([s.get("mean", 0.0) for s in result["stats"]]))


def ab_test(args):
    common = {k: args[k] for k in ("pid", "timeout_ms") if args.get(k) is not None}
    name, settle, repeats = args["name"], int(args.get("settle") or 8), min(max(int(args.get("repeats") or 3), 1), 8)
    seed = int(args["seed"]) if args.get("seed") is not None else random.randrange(1 << 31)
    rng = random.Random(seed)
    order = [side for _ in range(repeats) for side in rng.sample("ab", 2)]
    settles = [settle + rng.randint(0, settle) for _ in order]
    read_args = {k: args[k] for k in (*TARGET, *READ_TARGET) if args.get(k) is not None}
    compare_args = {k: args.get(k) for k in COMPARE_OPTIONS}
    original = dev_value_text(common, name)
    paths = {"a": [], "b": []}
    try:
        for side, frames in zip(order, settles):
            set_dev_value(common, name, args[side])
            paths[side].append(settled_read(common, read_args, frames)["path"])
    finally:
        restore_dev_value(common, name, original)

    a_vs_b = [compare(a, b, **compare_args) for a, b in zip(paths["a"], paths["b"])]
    noise = [compare(paths[side][0], other, rect_a=rect, rect_b=rect, pngs=False, percentiles=False)
             for side, rect in (("a", args.get("rect_a")), ("b", args.get("rect_b"))) for other in paths[side][1:]]
    for result in a_vs_b + noise:
        if not result.get("ok"):
            return result
    a_vs_b_mean = float(np.median([pair_mean_diff(r) for r in a_vs_b]))
    result = {"ok": True, "name": name, "restored": original, "order": "".join(order), "settles": settles, "seed": seed, "paths": paths, "a_vs_b": a_vs_b[0] if len(a_vs_b) == 1 else a_vs_b,
              "a_vs_b_mean_abs_diff": a_vs_b_mean}
    if noise:
        noise_mean = max(pair_mean_diff(r) for r in noise)
        result.update(noise_mean_abs_diff=noise_mean, within_noise=a_vs_b_mean <= noise_mean,
                      noise_differing_pixels=max(r["differing_pixels"] for r in noise))
    return result


SWEEP_DIR = os.path.join(READBACK_ROOT, "sweeps")
SWEEP_MAX_VALUES = 8
LOG_PROBLEM = re.compile(r"(?:\|\s*(?:WARN|ERROR)\s*\||\[(?:WARNING|ERROR)\])(.*)")  # ReShade.log, Luma 2's Luma.log
LOG_VARIABLE = re.compile(r"\b(?:0x)?[0-9A-Fa-f]{9,}\b|\b\d+(?:\.\d+)?(?![0-9A-Fa-fx])")  # 64 bit addresses and decimal numbers, not shader hashes


def sweep_values(knob, exclude, include_core):
    """(values to try, None) of a dev value next to its current one, or (None, why it is skipped)"""
    name, kind, current = knob["name"], knob["kind"], knob.get("value")
    if name.startswith("core.") and not include_core:
        return None, "core.* (include_core)"
    if knob.get("group", "Game") != "Game" and not include_core:  # Luma 2
        return None, f"{knob['group']} setting (include_core)"
    if any(fnmatch.fnmatchcase(name, pattern) for pattern in SWEEP_ONE_SHOTS):
        return None, "one-shot"
    if any(fnmatch.fnmatchcase(name, pattern) for pattern in exclude):
        return None, "excluded"
    if knob.get("disabled_reason"):
        return None, f"can't be changed now: {knob['disabled_reason']}"
    if knob.get("may_need_restart"):
        return None, "waits for a restart"
    if kind == "toggle":
        return [0 if current else 1], None
    low, high = knob.get("min"), knob.get("max")
    if low is None or high is None or high - low > 1e6:
        return None, "no range"
    if kind == "float":
        values = [low, high]
    else:
        values = [round(v) for v in np.linspace(low, high, min(int(high - low) + 1, SWEEP_MAX_VALUES))]
    return [v for v in values if v != current and v not in knob.get("disabled_values", [])], None


def sweep(args):
    common = {k: args[k] for k in ("pid", "timeout_ms") if args.get(k) is not None}
    settle = int(args.get("settle") or 8)
    read_args = {k: args[k] for k in (*TARGET, *READ_TARGET) if args.get(k) is not None}
    if not read_args.keys() & {"index", "hash", "view"}:
        read_args["view"] = "swapchain"
    status = game_call("status", common)
    common["pid"] = status["pid"]  # A game started in the meantime isn't swept on
    log_path = find_log(common["pid"])
    knobs = [k for k in read_dev_values(common, args.get("filter")) if k["kind"] in ("toggle", "int", "float")]
    os.makedirs(SWEEP_DIR, exist_ok=True)
    report_path = os.path.join(SWEEP_DIR, f"{time.strftime('%Y%m%d_%H%M%S')}_p{status.get('pid')}.json")
    report = {"game": status.get("game"), "target": read_args, "settle": settle, "state": "running", "skipped": {}, "results": []}

    swept = []
    for knob in knobs:
        values, skipped = sweep_values(knob, args.get("exclude") or [], bool(args.get("include_core")))
        if skipped:
            report["skipped"][knob["name"]] = skipped
        else:
            swept.append((knob, values))

    def save():
        write_json(report_path, report, indent=1)

    def new_problems(original=False):
        """The log's problems since the last call, without what it also says with the original values"""
        nonlocal log_offset
        with open(log_path, "rb") as f:
            f.seek(log_offset)
            data = f.read()
        log_offset += len(data)
        fresh = {}
        for text in LOG_PROBLEM.findall(data.decode("utf-8", errors="replace")):
            message = LOG_VARIABLE.sub("#", text)
            if message not in known_messages:
                fresh.setdefault(message, f"log: {text.strip()[:300]}")
        if original:
            known_messages.update(fresh)
        return list(fresh.values())

    def measure(original=False):
        """A read after the settle frames, its (texels, kind) and how many values are NaN/Inf, with what is wrong with it"""
        read = settled_read(common, read_args, settle)
        image = load_texels(read["path"])[:2]
        nonfinite = sum(int((~np.isfinite(channel)).sum()) for channel in decoded_channels(*image))
        reasons = new_problems(original)
        if has_compilation_errors(game_call("status", common)) and not has_compilation_errors(status):
            reasons.append("shader compilation errors (luma_shader_state)")
        return read, image, nonfinite, reasons

    def difference(a, b):
        if a[0].shape != b[0].shape or a[1] != b[1]:
            return 1e9  # Another size or format
        finite = functools.partial(np.nan_to_num, posinf=0, neginf=0)
        return float(np.mean([np.abs(finite(x) - finite(y)).mean() for x, y in zip(decoded_channels(*a), decoded_channels(*b))]))

    def judge(result, noise):
        result["noise"] = noise
        if "reasons" not in result:
            result["verdict"] = "changed" if result["mean_abs_diff"] > 2 * noise else "no_change"

    known_messages, log_offset = set(), max(0, os.path.getsize(log_path) - LOG_TAIL_BYTES)
    new_problems(original=True)
    trying = {"name": None, "value": None}
    try:
        save()
        first_read, first, _, _ = measure(original=True)
        discard_readback(first_read["path"])
        base_read, base, base_nonfinite, _ = measure(original=True)
        discard_readback(base_read["path"])
        noise = difference(first, base)
        del first
        for knob, values in swept:
            original = knob_text(knob)
            measured = []
            try:
                for value in values:
                    trying = {"name": knob["name"], "value": value}
                    try:
                        set_dev_value(common, knob["name"], value)
                        read, seen, nonfinite, reasons = measure()
                    except RuntimeError as e:
                        backend.raise_if_cancelled()
                        report["results"].append(trying)
                        trying.update(verdict="fail", reasons=[str(e), *new_problems()])
                        save()
                        restore_dev_value(common, knob["name"], original)  # Waits until the game answers again, or ends the sweep
                        continue
                    if nonfinite > base_nonfinite:
                        reasons.append(f"{nonfinite} NaN/Inf values ({base_nonfinite} with the original value)")
                    trying["mean_abs_diff"] = difference(base, seen)
                    if reasons:
                        postprocess_resource(read, {"preview": True})
                        trying.update(verdict="fail", reasons=reasons, path=read["path"], preview=read.get("preview"))
                    else:
                        discard_readback(read["path"])
                    judge(trying, noise)
                    measured.append(trying)
                    report["results"].append(trying)
                    save()
            finally:
                restore_dev_value(common, knob["name"], original)
            trying = {"name": knob["name"], "value": original}
            after_read, after, after_nonfinite, after_reasons = measure(original=True)
            discard_readback(after_read["path"])
            if after_nonfinite > base_nonfinite:
                after_reasons.append(f"{after_nonfinite} NaN/Inf values left after the original value was restored")
            if after_reasons:
                report["results"].append({**trying, "verdict": "fail", "reasons": after_reasons})
            drift = max(noise, difference(base, after))
            for result in measured:  # Again, now that the scene's drift over this knob's values is known
                judge(result, drift)
            base, base_nonfinite = after, after_nonfinite
            save()
        report["state"] = "finished"
    except RuntimeError as e:
        report["state"] = f"stopped: {e}"
        if not backend.cancelled and "verdict" not in trying:
            report["results"].append({**trying, "verdict": "fail", "reasons": [str(e)]})
        done = {r["name"] for r in report["results"]} | {trying["name"]}
        report["not_run"] = [k["name"] for k, _ in swept if k["name"] not in done]
        if backend.cancelled:
            raise
    finally:
        try:
            with backend.shield():
                current = {k["name"]: k.get("value") for k in read_dev_values(common, args.get("filter"))}
            report["not_restored"] = [k["name"] for k, _ in swept if current.get(k["name"]) != k["value"]]
        except RuntimeError as e:
            report["not_restored"] = f"unknown: {e}"
        finally:
            save()
    counts = {verdict: sum(r["verdict"] == verdict for r in report["results"]) for verdict in ("fail", "changed", "no_change")}
    return {"ok": True, "state": report["state"], **counts, "not_run": report.get("not_run", []), "skipped": report["skipped"], "not_restored": report["not_restored"], "failures": [r for r in report["results"] if r["verdict"] == "fail"],
            "unproven": [f"{r['name']}={r['value']}" for r in report["results"] if r["verdict"] == "no_change"], "report": report_path}


def postprocess_watch(watch):
    for sample in [*watch["events"], *([watch["last"]] if "last" in watch else [])]:
        if "hex_dwords" in sample:
            floats, uints = dword_views(sample.pop("hex_dwords"))
            sample["values"] = " ".join(f"{v:.6g}" for v in floats) + " | " + " ".join(f"0x{u:08X}" for u in uints)


def perf(args):
    common = {"pid": args["pid"]} if args.get("pid") is not None else {}
    window = {k: args[k] for k in ("frames", "settle") if args.get(k) is not None}
    # A window waits frames + settle presents: allow 10 fps
    window["timeout_ms"] = args.get("timeout_ms") or min(max(TIMEOUT_MS, (int(args.get("frames") or 120) + int(args.get("settle") or 30)) * 100), TIMEOUT_MS_RANGE[1])
    name = args.get("name")
    if not name:
        return backend.call("perf", {**window, **common})
    values = args.get("values") or []
    if not values:
        return {"ok": False, "error": "Pass 'values' with 'name'"}
    rounds = min(max(int(args.get("rounds") or 3), 1), 10)
    original = dev_value_text(common, name)
    windows = {json.dumps(v): [] for v in values}
    try:
        for r in range(rounds):
            # Rotated, so no value always runs first (after the change of the previous round)
            for value in values[r % len(values):] + values[: r % len(values)]:
                set_dev_value(common, name, value)
                windows[json.dumps(value)].append(game_call("perf", {**window, **common}))
    finally:
        restore_dev_value(common, name, original)

    def median_of(results, key):
        medians = [r[key]["median"] for r in results if "median" in r[key]]
        return float(np.median(medians)) if medians else None

    return {"ok": True, "name": name, "restored": original, "rounds": rounds,
            "values": [{"value": json.loads(k), "cpu_frame_ms": median_of(rs, "cpu_frame_ms"), "gpu_frame_ms": median_of(rs, "gpu_frame_ms"),
                        "per_round_cpu": [r["cpu_frame_ms"].get("median") for r in rs], "per_round_gpu": [r["gpu_frame_ms"].get("median") for r in rs],
                        "render_resolution": rs[-1].get("render_resolution")} for k, rs in windows.items()]}


def call_tool(name, args):
    # Tools that don't need the game (or only for a lookup)
    if name == "luma_list_games":
        return {"ok": True, "pids": backend.list_pids(), "connected": backend.pid}
    if name == "luma_log":
        return tail_log(args)
    if name == "luma_compare":
        return compare(args["a"], args["b"], **{k: args.get(k) for k in COMPARE_OPTIONS})
    if name == "luma_capture_pass":
        common = {k: args[k] for k in ("pid", "timeout_ms") if args.get(k) is not None}
        return capture_pass(common, int(args["index"]), args["case"], args.get("max_flip"), bool(args.get("overwrite")))
    if name == "luma_golden":
        return golden(args["path"], args["case"], args["backend"], bool(args.get("accept")), args.get("max_flip"))
    if name == "luma_ab":
        return ab_test(args)
    if name == "luma_sweep":
        return sweep(args)
    if name == "luma_perf":
        return perf(args)
    if name == "luma_trace_diff":
        return trace_diff(args["a"], args["b"], int(args.get("max_blocks") or 60))

    opts = {k: args.pop(k) for k in list(args) if k in BRIDGE_ONLY_ARGS}
    pid = args.get("pid")
    result = backend.call(name[len("luma_"):], args)
    if not result.get("ok"):
        return result
    if name == "luma_read_resource" and "path" in result:
        postprocess_resource(result, opts)
    elif name == "luma_sr_capture":
        for texture in result.get("textures", []):
            if "path" in texture:
                postprocess_resource(texture, opts)
    elif name == "luma_watch":
        for watch in result.get("watches", []):
            postprocess_watch(watch)
    elif name == "luma_read_pass":
        for read in result["reads"]:
            if "path" in read:
                postprocess_resource(read, opts)
            elif "hex_dwords" in read:
                postprocess_cbuffer(read, None)
    elif name == "luma_read_cbuffer":
        postprocess_cbuffer(result, opts.get("rows"))
    elif name == "luma_trace_capture" and opts.get("save_as"):
        result["saved_as"] = save_trace(opts["save_as"], pid)
    return result


# Loaded up front even when the tools are deferred (Claude Code truncates it at 2048 chars)
INSTRUCTIONS = (
    "Live inspection of a running Luma 1.0 or Luma 2 Development build (pipe \\\\.\\pipe\\luma-mcp-<pid>, one game at a time; luma_list_games when several run). "
    "Prefer it over the RenoDX DevKit for what only Luma sees: its injected passes (DLSS/FSR, SMAA, bloom, AO, display composition), merged deferred "
    "context work, which shader variant/replacement ran, the game mod's dev knobs and counters.\n"
    "Flow: luma_status -> luma_trace_capture (trigger=<hash> for a pass that doesn't draw every frame) -> luma_trace_list -> luma_trace_get / "
    "luma_read_resource / luma_read_cbuffer by entry index; luma_read_pass: several of them from one frame. Rare events in play: luma_watch.\n"
    "Readbacks are files in %TEMP%\\luma-mcp (.bin + .json + a .png preview to open with Read) plus channel stats in the result; luma_compare diffs two .bin (metrics=[\"flip\"]: perceptual score), luma_golden checks one against a per-backend baseline.\n"
    "A/B: luma_ab name=<dev value> a=.. b=.. (restores the value, gives the noise floor); all dev values: luma_sweep; manual: luma_dev_values -> luma_set_dev_value "
    "(live, not saved; Luma 2 saves it) -> read back; one-shot knobs report in luma_log. Frame times: luma_perf (name + values).\n"
    "Luma 2 only: luma_patch_state, luma_set_recipe, luma_profile (hitches).\n"
    "'ignored_args' in a result means a misspelt or unknown argument. A timeout usually means the game isn't presenting (minimized, paused, "
    "in a loading screen or a debugger): luma_status still answers then (presenting=false)."
)


class RpcError(Exception):
    def __init__(self, code, message, data=None):
        super().__init__(message)
        self.code, self.data = code, data


def handle(message):
    method = message.get("method")
    params = message.get("params") or {}
    if not isinstance(params, dict) or not isinstance(params.get("_meta", {}), dict):
        raise RpcError(-32602, "params and its _meta must be objects")
    version = params.get("_meta", {}).get(META + "protocolVersion")
    if version is None:  # Legacy
        return dispatch(method, params)
    if version not in MODERN_VERSIONS:
        raise RpcError(-32022, "Unsupported protocol version", {"supported": list(MODERN_VERSIONS), "requested": version})
    if META + "clientCapabilities" not in params["_meta"]:
        raise RpcError(-32602, f"Missing {META}clientCapabilities in _meta")
    if method == "server/discover":  # Modern only, a legacy client gets "unknown method" as before
        result = {"supportedVersions": list(MODERN_VERSIONS), "capabilities": {"tools": {}}, "instructions": INSTRUCTIONS}
    else:
        result = dispatch(method, params)
    result.update(resultType="complete", _meta={META + "serverInfo": SERVER_INFO})
    if method in ("server/discover", "tools/list"):
        result.update(ttlMs=LIST_TTL_MS, cacheScope="public")
    return result


def dispatch(method, params):
    if method == "initialize":
        requested = params.get("protocolVersion")
        return {"protocolVersion": requested if requested in LEGACY_VERSIONS else LEGACY_VERSIONS[0],
                "capabilities": {"tools": {}}, "serverInfo": SERVER_INFO, "instructions": INSTRUCTIONS}
    if method == "tools/list":
        return {"tools": TOOLS}
    if method == "tools/call":
        name, args = params.get("name"), dict(params.get("arguments") or {})
        if name not in TOOL_PROPERTIES:
            raise RpcError(-32602, f"Unknown tool {name}")
        unknown = set(args) - TOOL_PROPERTIES[name]
        # Execution failures (a missing file, a bad regex, a lost game) go back as tool results the model can act on, not protocol errors
        try:
            result = call_tool(name, args)
        except Exception as e:
            result = {"ok": False, "error": str(e) if isinstance(e, RuntimeError) else f"{type(e).__name__}: {e}"}
        # Bridge-side tools drop unknown arguments, game-side ones get them reported by the backend too
        if unknown:
            result["ignored_args"] = sorted(unknown | set(result.get("ignored_args", [])))
        return {"content": [{"type": "text", "text": json.dumps(result, separators=(",", ":"))}], "isError": not result.get("ok", False)}
    if method == "ping":  # Legacy only, harmless to answer in the modern era too
        return {}
    raise RpcError(-32601, f"Unknown method {method}")


def test_cancel():
    """Cancels luma_ab while a fake game holds its wait_frames: the call ends at once, its pipe closes, the dev value is restored."""
    import _winapi

    global PIPE_PREFIX
    real_prefix, PIPE_PREFIX = PIPE_PREFIX, "luma-mcp-selftest-"
    calls, waiting, disconnected = [], threading.Event(), threading.Event()

    def serve(pipe):
        try:
            while True:
                size = struct.unpack("<I", _winapi.ReadFile(pipe, 4)[0])[0]
                request = _winapi.ReadFile(pipe, size)[0].decode().splitlines()
                calls.append(request)
                if request[0] == "wait_frames":
                    waiting.set()
                    _winapi.ReadFile(pipe, 4)  # Never answers: returns when the client closes the pipe
                reply = json.dumps({"ok": True, "values": [{"name": "knob", "kind": "int", "value": 7}]}).encode()
                _winapi.WriteFile(pipe, struct.pack("<I", len(reply)) + reply)
        except OSError:
            disconnected.set()
        finally:
            _winapi.CloseHandle(pipe)

    def listen():
        for _ in range(2):
            pipe = _winapi.CreateNamedPipe(f"{PIPE_DIR}{PIPE_PREFIX}1", _winapi.PIPE_ACCESS_DUPLEX, 0, 255, 1 << 16, 1 << 16, 0, 0)
            try:
                _winapi.ConnectNamedPipe(pipe)
            except OSError as e:
                if e.winerror != 535:  # ERROR_PIPE_CONNECTED
                    raise
            threading.Thread(target=serve, args=(pipe,), daemon=True).start()

    threading.Thread(target=listen, daemon=True).start()
    threading.Thread(target=lambda: waiting.wait(10) and backend.cancel(), daemon=True).start()
    start = time.monotonic()
    try:
        ab_test({"pid": 1, "name": "knob", "a": 0, "b": 1})
        raise AssertionError("not cancelled")
    except RuntimeError as e:
        assert str(e) == "Cancelled", e
    assert time.monotonic() - start < 3 and disconnected.wait(3)
    assert calls[-1][0] == "set_dev_value" and "value=7" in calls[-1], calls
    backend.cancelled = False
    backend.close()
    PIPE_PREFIX = real_prefix


def test_both_builds(root):
    """A Luma 1.0 and a Luma 2 game at the same time, over real pipes: which one a call reaches, what each lacks, and what they answer differently"""
    import _winapi

    global PIPE_PREFIX, backend
    real_prefix, PIPE_PREFIX = PIPE_PREFIX, "luma-mcp-selftest-both-"
    real_backend, backend = backend, Backend()
    logs = {11: os.path.join(root, "one", "ReShade.log"), 12: os.path.join(root, "two", "Luma.log")}
    for path, text in zip(logs.values(), ("12:00:00:000 [1] | ERROR | old\n", "12:00:00.000 [1] [ERROR] new\n12:00:00.000 [1] [INFO] fine\n")):
        os.makedirs(os.path.dirname(path))
        with open(path, "w") as f:
            f.write(text)
    dwords = "".join(f"{struct.unpack('<I', struct.pack('<f', v))[0]:08X}" for v in range(8))
    knob = {"name": "Game.knob", "kind": "int", "value": 1, "min": 0, "max": 3, "group": "Game"}
    target = os.path.join(root, "rt_p12_f1.bin")
    requests, dev_values = [], [knob]

    def answer(pid, tool, args):
        requests.append((pid, tool, args))
        if tool == "status":
            exe = os.path.join(os.path.dirname(logs[pid]), "game.exe")
            return {"ok": True, "pid": pid, "game": "fake", "exe_path": exe} | (
                {"luma": 2, "log_path": logs[12], "shaders": {"has_compilation_errors": True}} if pid == 12 else {"has_compilation_errors": False})
        if tool == "read_cbuffer":
            return {"ok": True, "first_constant": 16, "num_constants": 16, "hex_dwords": dwords} | ({"bound_range_only": True} if pid == 12 else {})
        if pid == 12 and tool == "dev_values":
            return {"ok": True, "values": dev_values}
        if pid == 12 and tool == "mv_patches":
            shader = {"hash": "0x12345678", "stage": "PS", "patch": "mask (alpha blended)", "patched": False, "refusal": "no bytecode"}
            return {"ok": True, "shaders": [shader], "totals": {"vs_patched": 0, "vs_refused": 0, "ps_patched": 2, "ps_refused": 1}, "matched": 1, "offset": 0,
                    "returned": 1, "devices": [{"masks_only": True, "textures": [{"name": "mv_reactive", "resource": "0x10"}]}]}
        if pid == 12 and tool == "get_settings":
            return {"ok": True, "compile_defines": {"DEVELOPMENT": "1", "SHARED": "1"}}
        if pid == 12 and tool == "trace_get":
            return {"ok": True, "stage": "PS", "hash": "0x12345678", "viewport0": {"width": 2, "height": 2}, "rtvs": [{"slot": 0}],
                    "cbs": [{"stage": "VS", "slot": 0, "space": 1 if args["index"] == "1" else 0}, {"stage": "PS", "slot": 2, "space": 2 if args["index"] == "2" else 0}],
                    "custom_shader": {"is_hlsl": True, "file": os.path.abspath(__file__), "defines": {"SHARED": "2"}, "include_dirs": [os.path.dirname(__file__)]}}
        if pid == 12 and tool == "read_pass":
            with open(target, "wb") as f:
                f.write(bytes(16))
            image = {"path": target, "format_id": 28, "view_format_id": 28, "width": 2, "rows": 2, "row_pitch": 8, "slices": 1, "depth": 1, "height": 2}
            return {"ok": True, "frame": 5, "reads": [{"read": "rtv:0", **image},
                    {"read": "cb:2", "first_constant": 16, "num_constants": 16, "bound_range_only": True, "hex_dwords": dwords}]}
        return {"ok": False, "error": f"Unknown tool '{tool}'" if pid == 11 else f"unknown tool '{tool}' (Luma 2 serves status)"}

    def serve(pid, pipe):
        try:
            while True:
                size = struct.unpack("<I", _winapi.ReadFile(pipe, 4)[0])[0]
                tool, *lines = _winapi.ReadFile(pipe, size)[0].decode().splitlines()
                reply = json.dumps(answer(pid, tool, dict(line.split("=", 1) for line in lines))).encode()
                _winapi.WriteFile(pipe, struct.pack("<I", len(reply)) + reply)
        except OSError:
            _winapi.CloseHandle(pipe)

    def listen(pid, pipe):
        while True:
            try:
                _winapi.ConnectNamedPipe(pipe)
            except OSError as e:
                if e.winerror != 535:  # ERROR_PIPE_CONNECTED
                    raise
            threading.Thread(target=serve, args=(pid, pipe), daemon=True).start()
            pipe = create(pid)

    def create(pid):
        return _winapi.CreateNamedPipe(f"{PIPE_DIR}luma-mcp-selftest-both-{pid}", _winapi.PIPE_ACCESS_DUPLEX, 0, 255, 1 << 16, 1 << 16, 0, 0)

    def error(tool, /, **args):
        try:
            result = call_tool(tool, args)
        except RuntimeError as e:
            return str(e)
        return result.get("error", "")

    for pid in logs:
        threading.Thread(target=listen, args=(pid, create(pid)), daemon=True).start()
    assert call_tool("luma_list_games", {})["pids"] == [11, 12]
    assert "pass 'pid'" in error("luma_status")
    assert call_tool("luma_status", {"pid": 12})["luma"] == 2 and "luma" not in call_tool("luma_status", {"pid": 11})
    assert call_tool("luma_status", {})["pid"] == 11  # The connected one

    for name in sorted(LUMA2_TOOLS):
        assert "is a Luma 2 tool, and this game runs Luma 1.0" in error("luma_" + name, pid=11), name
        assert "older than this bridge" in error("luma_" + name, pid=12), name
    patches = call_tool("luma_mv_patches", {"pid": 12, "refused_only": True, "stage": "PS"})
    assert patches["shaders"][0]["refusal"] == "no bytecode" and patches["devices"][0]["textures"][0]["name"] == "mv_reactive", patches
    assert requests[-1][:2] == (12, "mv_patches") and requests[-1][2]["refused_only"] in ("1", "true") and requests[-1][2]["stage"] == "PS", requests[-1]
    assert "older than this bridge" in error("luma_mv_patches", pid=11)

    for pid, path in logs.items():
        LOG_PATHS.pop(pid, None)
        read = call_tool("luma_log", {"pid": pid})
        assert os.path.samefile(read["path"], path) and len(LOG_PROBLEM.findall("\n".join(read["lines"]))) == 1, read
        LOG_PATHS.pop(pid)
    assert has_compilation_errors(call_tool("luma_status", {"pid": 12})) and not has_compilation_errors(call_tool("luma_status", {"pid": 11}))

    # The same 2 rows: c16 and c17 of the shader's view in Luma 2, the start of the buffer in 1.0
    assert "outside" not in "".join(call_tool("luma_read_cbuffer", {"pid": 12, "slot": 0})["rows"])
    assert all("outside" in row for row in call_tool("luma_read_cbuffer", {"pid": 11, "slot": 0})["rows"])

    assert dev_value_text({"pid": 12}, "Game.knob") == "1"
    assert sweep_values(knob, [], False) == ([0, 2, 3], None)
    assert sweep_values({**knob, "disabled_values": [2]}, [], False) == ([0, 3], None)
    for skipped in ({"group": "Luma"}, {"disabled_reason": "needs HDR"}, {"may_need_restart": True}):
        assert sweep_values(knob | skipped, [], False)[0] is None, skipped
    assert sweep_values({**knob, "group": "Luma"}, [], True)[0]
    dev_values[:] = [0.0] * 10
    assert "ten unnamed dev sliders" in error("luma_ab", pid=12, name="Game.knob", a=0, b=1)

    assert "register spaces [2]" in error("luma_capture_pass", pid=12, index=2, case="two/pass")
    result = call_tool("luma_capture_pass", {"pid": 12, "index": 1, "case": "two/pass"})  # The VS' space doesn't matter
    assert result["ok"] and requests[-2][2]["reads"] == "rtv:0,cb:2", (result, requests[-2])
    with open(os.path.join(result["case"], "case.json")) as f:
        case = json.load(f)
    assert case["defines"] == {"DEVELOPMENT": "1", "SHARED": "2"} and case["include_dirs"] == ["Scripts"], case
    assert case["cbs"] == [{"slot": 2, "file": "cb2.bin", "first_constant": 0, "num_constants": 0}], case

    backend.close()
    backend, PIPE_PREFIX = real_backend, real_prefix


def test_ab_and_sweep(root):
    """luma_ab and luma_sweep against a fake game whose light blinks with a period of 18 frames, the time a, b, a, b takes with a fixed settle of 8"""
    global backend, SWEEP_DIR, RESTORE_WAIT_S
    real_backend, SWEEP_DIR = backend, os.path.join(root, "sweeps")
    log = os.path.join(root, "ReShade.log")
    with open(log, "w") as f:
        f.write("12:00:00:000 [1] | WARN  | Slow frame 12\n12:00:00:000 [1] | ERROR | Shader 0xAAAAAAAA failed\n")

    class FakeGame(Backend):
        def __init__(self, blinks):
            super().__init__()
            self.frame, self.blinks, self.reads, self.pid = 0, blinks, 0, 1
            self.values = {"real": 0, "dead": 1, "breaks": 0, "mode": 1, "gain": 0.5, "free": 1.0, "dump_x": 0, "core.x": 0}
            self.mode_nan = self.mode_logs = self.closed = False
            self.stalled, self.stall_calls = 0, 1  # Calls that still time out, and how many do from read "hang_at" on

        def list_pids(self):
            return [] if self.closed else [1]

        def call(self, name, args):
            self.raise_if_cancelled()
            if self.stalled and name != "status":
                self.stalled -= 1
                raise RuntimeError("timeout")
            if name == "status":
                return {"ok": True, "game": "fake", "pid": 1, "has_compilation_errors": False, "exe_path": os.path.join(root, "fake.exe")}
            if name == "dev_values":
                ranges = {"mode": {"kind": "int", "min": 0, "max": 2}, "gain": {"kind": "float", "min": 0, "max": 1}, "free": {"kind": "float"}}
                return {"ok": True, "values": [{"name": n, "value": bool(v) if n not in ranges else v, **ranges.get(n, {"kind": "toggle"})}
                                               for n, v in self.values.items() if (args.get("filter") or "") in n] + [{"name": "count", "kind": "counter", "value": 3}]}
            if name == "set_dev_value":
                self.values[args["name"]] = float(args["value"]) if args["name"] in ("gain", "free") else int(args["value"])
                if self.mode_logs and self.values["mode"] != 1:
                    with open(log, "a") as f:
                        f.write("12:00:01:000 [1] | WARN  | Slow frame 34\n12:00:01:000 [1] | ERROR | Shader 0xBBBBBBBB failed\n")
            elif name == "wait_frames":
                self.frame += args["frames"]
            elif name == "read_resource":
                self.frame += 1
                self.reads += 1
                if self.reads == self.hang_at:
                    self.stalled = self.stall_calls - 1
                    raise RuntimeError("timeout")
                if self.reads == self.cancel_at:
                    self.cancel()
                    self.raise_if_cancelled()
                values = self.values
                light = 0.2 + 0.1 * values["real"] + 0.05 * values["mode"] + 0.1 * values["gain"] + (0.3 if self.blinks and self.frame % 18 < 9 else 0)
                pixels = np.full((4, 4, 4), light, np.float32)
                pixels[3] += self.reads * self.moving_row
                if values["breaks"] or (self.mode_nan and values["mode"] == 0):
                    pixels[0, 0, 0] = np.nan
                path = os.path.join(root, f"fake_p1_f{self.reads}.bin")
                with open(path, "wb") as f:
                    f.write(pixels.tobytes())
                return {"ok": True, "path": path, "dimension": "2d", "width": 4, "height": 4, "depth": 1, "slices": 1, "format": "R32G32B32A32_FLOAT", "format_id": 2,
                        "view_format": "R32G32B32A32_FLOAT", "view_format_id": 2, "row_pitch": 64, "rows": 4, "block_compressed": False}
            return {"ok": True}

        cancel_at = hang_at = moving_row = 0

    def run_sweep(**state):
        """(result or None if cancelled, the report's results by (name, value), report) of a sweep of a game in that state"""
        global backend, SWEEP_DIR
        backend = FakeGame(blinks=False)
        vars(backend).update(state)
        SWEEP_DIR = tempfile.mkdtemp(dir=root)
        try:
            result = sweep({})
        except RuntimeError as e:
            assert "Cancelled" in str(e), e
            result = None
        with open(os.path.join(SWEEP_DIR, os.listdir(SWEEP_DIR)[0])) as f:
            report = json.load(f)
        return result, {(r["name"], r["value"]): r for r in report["results"]}, report

    real_restore_wait = RESTORE_WAIT_S
    try:
        # A value that does nothing under the blinking light: a, b, a, b in step with it called it a difference every time
        verdicts = []
        for seed in range(40):
            backend = FakeGame(blinks=True)
            result = ab_test({"name": "dead", "a": 0, "b": 1, "seed": seed})
            assert result["order"].count("a") == result["order"].count("b") == 3 and all(8 <= s <= 16 for s in result["settles"]), result
            verdicts.append(result["within_noise"])
        assert sum(verdicts) >= 35, verdicts
        backend = FakeGame(blinks=True)
        again = ab_test({"name": "dead", "a": 0, "b": 1, "seed": 39})
        assert (again["order"], again["settles"]) == (result["order"], result["settles"])
        backend = FakeGame(blinks=False)
        assert not ab_test({"name": "real", "a": 0, "b": 1})["within_noise"] and backend.values["real"] == 0
        # Only the last row moves, outside of the compared rect
        backend = FakeGame(blinks=False)
        backend.moving_row = 10
        result = ab_test({"name": "real", "a": 0, "b": 1, "rect_a": [0, 0, 4, 2], "rect_b": [0, 0, 4, 2]})
        assert not result["within_noise"] and result["noise_mean_abs_diff"] == 0, result

        backend = FakeGame(blinks=False)
        original = dict(backend.values)
        result = sweep({})
        report = json.load(open(result["report"]))
        verdicts = {(r["name"], r["value"]): r["verdict"] for r in report["results"]}
        assert verdicts == {("real", 1): "changed", ("dead", 0): "no_change", ("breaks", 1): "fail", ("mode", 0): "changed", ("mode", 2): "changed",
                            ("gain", 0): "changed", ("gain", 1): "changed"}, verdicts
        assert "NaN" in result["failures"][0]["reasons"][0] and result["unproven"] == ["dead=0"] and result["not_restored"] == [], result
        assert result["skipped"] == {"free": "no range", "dump_x": "one-shot", "core.x": "core.* (include_core)"} and report["state"] == "finished" and backend.values == original, result
        left = sorted(f for f in os.listdir(root) if f.startswith("fake_p1"))
        assert [os.path.splitext(f)[1] for f in left if os.path.splitext(f)[0] == os.path.splitext(os.path.basename(result["failures"][0]["path"]))[0]] == [".bin", ".json", ".png"], left

        # Reads: 2 base ones, then per knob its values and the one after it is restored: "real" 3-4, "dead" 5-6, "breaks" 7-8, "mode" 9-11
        result, _, _ = run_sweep(hang_at=4)
        assert result["fail"] == 1 and result["state"].startswith("stopped") and set(result["not_run"]) >= {"dead", "gain"} and backend.values == original, result

        # Cancelled in the middle of a value: restored, and the report says where it stopped
        result, _, report = run_sweep(cancel_at=3)
        assert result is None and backend.values == original and report["state"].startswith("stopped") and report["not_restored"] == [], (backend.values, report)

        # A stall that ends: the value fails, is restored once the game answers again, and the sweep goes on
        result, results, report = run_sweep(hang_at=3, stall_calls=3)
        assert result["state"] == "finished" and results["real", 1]["verdict"] == "fail" and results["dead", 0]["verdict"] == "no_change", report
        assert backend.values == original and result["not_restored"] == [] and result["not_run"] == [], result

        # What a knob's first value proved survives a stall that doesn't end and a cancel at its second one
        RESTORE_WAIT_S = 0.05
        result, results, report = run_sweep(mode_nan=True, hang_at=10, stall_calls=10**6)
        assert "NaN" in results["mode", 0]["reasons"][0] and os.path.isfile(results["mode", 0]["preview"]) and results["mode", 2]["verdict"] == "fail", report
        assert result["state"].startswith("stopped") and result["not_run"] == ["gain"] and result["not_restored"], result
        result, results, report = run_sweep(mode_nan=True, cancel_at=10)
        assert result is None and "NaN" in results["mode", 0]["reasons"][0] and report["not_run"] == ["gain"] and backend.values == original, report

        # A closed game isn't waited for
        RESTORE_WAIT_S = 60
        started = time.monotonic()
        result, _, _ = run_sweep(hang_at=3, stall_calls=10**6, closed=True)
        assert result["state"].startswith("stopped") and time.monotonic() - started < 5, result

        # The same error at two values is both values' problem, another shader's error in the old log doesn't hide it, a known warning with another number isn't new
        _, results, report = run_sweep(mode_logs=True)
        assert all(results["mode", v]["verdict"] == "fail" and results["mode", v]["reasons"] == ["log: Shader 0xBBBBBBBB failed"] for v in (0, 2)), report
    finally:
        backend, RESTORE_WAIT_S = real_backend, real_restore_wait


def test_pixels(root):
    """The per channel paths against the plain math on the fully decoded pixels, for every format"""
    rng = np.random.default_rng(1)

    def check_stats(got, values, context):
        for c, (g, e) in enumerate(zip(got, channel_stats(values), strict=True)):
            channel = values[..., c]
            if math.isfinite(e["mean"]):  # An Inf against a finite value differs by the biggest float32, whose sum overflows
                e["mean"] = float(channel[np.isfinite(channel)].mean(dtype=np.float64))
            assert g.keys() == e.keys(), (context, g, e)
            for k, v in e.items():  # The interpolation of the percentiles may round the last bit another way
                assert g[k] == v or math.isclose(g[k], v, rel_tol=1e-5 if k == "mean" else 1e-12), (context, k, g, e)

    def read_png(path):
        """write_png()'s image, which must use the Up filter"""
        with open(path, "rb") as f:
            data = f.read()
        width, height, _, color = struct.unpack(">IIBB", data[16:26])
        size = struct.unpack(">I", data[33:37])[0]
        rows = np.frombuffer(zlib.decompress(data[41:41 + size]), np.uint8).reshape(height, -1)
        assert color in (0, 2) and (rows[:, 0] == 2).all()
        return np.cumsum(rows[:, 1:], axis=0, dtype=np.uint8).reshape((height, width, 3) if color == 2 else (height, width))

    def random_readback(name, fmt):
        dtype, channels, kind = FORMATS[fmt]
        item, width, height = np.dtype(dtype).itemsize * channels, 37, 23
        pitch = (width * item + 255) & ~255  # Padded rows
        data = rng.integers(0, 256, (2, height, pitch), np.uint8)
        if kind in ("float", "float_x8x24") and item // channels == 4:
            values = rng.normal(0, 2, (2, height, width, channels)).round(1).astype(np.float32)  # Rounded: some values repeat
            values[0, 0].flat[:2] = np.nan, np.inf
            data[:, :, : width * item] = values.view(np.uint8).reshape(2, height, -1)
        data[1, 5:9] = 0
        path = os.path.join(root, f"{name}_{fmt}.bin")
        data.tofile(path)
        meta = {"path": path, "format": str(fmt), "view_format": str(fmt), "format_id": fmt, "view_format_id": fmt, "width": width, "rows": height, "row_pitch": pitch, "slices": 2, "depth": 1}
        write_meta(meta)
        return meta

    assert (decode(np.array([960 | 960 << 11 | 480 << 22], np.uint32)[None, None, None], "r11g11b10") == 1).all()  # 1.0 in each channel
    for fmt, (_, _, kind) in FORMATS.items():
        a, b = random_readback("a", fmt), random_readback("b", fmt)
        (va, _), (vb, _) = load_readback(a["path"]), load_readback(b["path"])
        check_stats(texel_stats(*load_texels(a["path"])[:2]), va, (fmt, kind))
        with np.errstate(over="ignore"):
            diff = np.abs(np.nan_to_num(va) - np.nan_to_num(vb))
            for rect in (None, [3, 2, 20, 11]):
                region = [4, 1, 9, 6]
                result, part = compare(a["path"], b["path"], region=region, rect_a=rect, rect_b=rect), crop(diff, rect)
                mask = region_mask(part, region)
                check_stats(result["stats"], part, (fmt, kind, rect))
                check_stats(result["region_stats"], part[:, mask], (fmt, kind, rect, "region"))
                check_stats(result["outside_region_stats"], part[:, ~mask], (fmt, kind, rect, "outside"))
                plane, y, x, c = np.unravel_index(int(np.argmax(part)), part.shape)
                top = result["max"]
                assert (top["plane"], top["y"], top["x"], top["channel"]) == (plane, y, x, c) and np.array_equal(top["a"], crop(va, rect)[plane, y, x], equal_nan=True), (fmt, top)
                assert result["differing_pixels"] == int((part.max(-1) > 1e-6).sum())
                assert result["nan_mismatch"] == int((np.isnan(crop(va, rect)) != np.isnan(crop(vb, rect))).sum())

    # PNGs: what was written comes back, in color and in gray
    png = os.path.join(root, "image.png")
    for shape in ((9, 7, 3), (9, 7)):
        image = rng.integers(0, 256, shape, np.uint8)
        write_png(png, image)
        assert np.array_equal(read_png(png), image)

    # Previews: known values, then the ones mapped by code against the same pixels mapped one by one
    def previewed(texels, kind, fmt):
        preview(texels, {"depth": 1}, kind, fmt, png)
        return read_png(png)

    assert (previewed(np.full((1, 2, 2, 4), [1, 0.5, 0, 1], np.float16), "float", 10) == [255, 186, 0]).all()
    for fmt in (10, 26):
        texels, kind, _ = load_texels(os.path.join(root, f"a_{fmt}.bin"))
        assert np.array_equal(previewed(texels, kind, fmt), previewed(decode(texels, kind), "float", 2)), fmt
    texels, kind, _ = load_texels(os.path.join(root, "a_24.bin"))
    assert np.array_equal(previewed(texels, kind, 24), (decode(texels, kind)[0, ..., :3] * 255 + 0.5).astype(np.uint8))


def test_compression(root):
    """Compressed files read the same, take less, keep their time, are left alone while young and tried again if they were in use"""
    import _winapi
    folder = os.path.join(root, "compressed")
    os.makedirs(folder)
    data = np.repeat(np.arange(50000, dtype=np.uint32), 4).tobytes()
    paths = [os.path.join(folder, name) for name in ("old_p1_f1.bin", "young_p1_f2.bin", "image.png", "free_p1_f3.bin")]
    for path in paths:
        with open(path, "wb") as f:
            f.write(data)
    aged = time.time() - 3600
    for path in (paths[0], *paths[2:]):
        os.utime(path, (aged, aged))
    report = os.path.join(folder, "report.json")
    write_json(report, "old")
    in_use = [_winapi.CreateFile(path, _winapi.GENERIC_READ, 0, 0, _winapi.OPEN_EXISTING, 0, 0) for path in (paths[0], report)]
    compress_readbacks(folder)
    _winapi.CloseHandle(in_use[0])
    assert size_on_disk(paths[0]) == len(data)
    compress_readbacks(folder)
    threading.Timer(0.2, _winapi.CloseHandle, (in_use[1],)).start()
    write_json(report, "new")  # Waits
    with open(report) as f:
        assert json.load(f) == "new"
    sizes = [size_on_disk(path) for path in paths]
    assert (sizes[0] < len(data)) == (sizes[3] < len(data)), sizes
    if sizes[3] == len(data):
        print("transparent compression isn't available on this volume: check skipped")
    with open(paths[0], "rb") as f:
        assert f.read() == data
    assert sizes[1:3] == [len(data)] * 2 and abs(os.path.getmtime(paths[0]) - aged) < 2, sizes
    on_disk = sizes[0] + sizes[1] + sizes[3]
    assert prune_readbacks(folder, on_disk, 60) == (0, on_disk)  # The cap is about what they take on disk


def self_test():
    """python Scripts/luma_mcp.py --self-test: the bridge-side math on synthetic R32_FLOAT readbacks, no game needed."""
    root = tempfile.mkdtemp(prefix="luma-mcp-selftest-")

    def readback(name, image, format_id=41):
        """R32_FLOAT from [h, w], or R32G32B32A32_FLOAT (format_id 2) from [h, w, 4]"""
        image = np.ascontiguousarray(image, np.float32)
        path = os.path.join(root, name + ".bin")
        image.tofile(path)
        with open(os.path.join(root, name + ".json"), "w") as f:
            json.dump({"format_id": format_id, "view_format_id": format_id, "width": image.shape[1], "rows": image.shape[0],
                       "row_pitch": image[0].nbytes, "slices": 1, "depth": 1}, f)
        return path

    ramp = np.tile((np.arange(16) + 0.5) / 16, (16, 1))
    full, same = readback("full", ramp), readback("same", ramp)
    result = compare(full, same, metrics=["correlation", "mean"])
    assert result["ok"] and result["differing_pixels"] == 0 and abs(result["metrics"]["correlation"] - 1) < 1e-6, result

    # The same ramp rendered at 50% into the top-left quarter of a full size target, stretched back over the whole frame
    sub_rect = np.zeros((16, 16))
    sub_rect[:8, :8] = (np.arange(8) + 0.5) / 8
    sub = readback("sub", sub_rect)
    result = compare(sub, full, rect_a=[0, 0, 8, 8], metrics=["correlation"])
    assert result["ok"] and result["resampled"] == "a" and result["metrics"]["correlation"] > 0.99, result
    assert compare(readback("small", sub_rect[:8, :8]), full)["ok"] is False  # Different sizes without rects

    halves = readback("halves", np.repeat([[0.0] * 8 + [1.0] * 8], 16, 0))
    checker = readback("checker", np.indices((16, 16)).sum(0) % 2)
    result = compare(halves, checker, metrics=["below:0.5", "detail"])
    assert result["metrics"]["a"]["below:0.5"] == 0.5 and result["metrics"]["a"]["detail"] == 0, result
    assert result["metrics"]["b"]["detail"] == 0.5, result
    assert compare(halves, checker, metrics=["bogus"])["ok"] is False

    # Golden: accept, the same image passes without leaving images, a changed one fails and keeps them
    global BASELINE_ROOT
    BASELINE_ROOT = os.path.join(root, "baselines")

    def rgba(name, image):
        return readback(name, image, 2)

    scene = np.ones((32, 32, 4)) * np.linspace(0.05, 4.0, 32)[None, :, None]
    shifted = scene.copy()
    shifted[8:24, 8:24, :3] *= [2.0, 0.5, 0.5]
    assert golden(rgba("scene", scene), "game/menu", "native")["ok"] is False  # No baseline yet
    assert golden(rgba("scene", scene), "game/menu", "native", accept=True)["max_flip"] == 1.0
    for case, backend_name in (("game/../x", "native"), ("..", "native"), ("game/menu", ".."), ("game/./x", "native")):
        assert "letters, digits" in golden(rgba("scene", scene), case, backend_name).get("error", ""), (case, backend_name)
    same_result = golden(rgba("scene2", scene), "game/menu", "native")
    try:
        import flip_evaluator  # noqa: F401
    except ImportError:
        assert same_result["ok"] is False and "flip-evaluator" in same_result["error"], same_result
        print("flip-evaluator missing: FLIP checks skipped")
    else:
        assert same_result["pass"] and same_result["flip"]["mode"] == "HDR" and "flip_png" not in same_result, same_result
        changed = golden(rgba("shifted", shifted), "game/menu", "native")
        assert not changed["pass"] and os.path.exists(changed["flip_png"]), changed
        assert golden(rgba("shifted", shifted), "game/menu", "native", accept=True, max_flip=100)["max_flip"] == 100
        assert golden(rgba("shifted2", shifted), "game/menu", "native")["pass"]
        os.remove(changed["flip_png"])
        os.remove(changed["diff_png"])
        os.remove(os.path.join(BASELINE_ROOT, "game", "menu", "native.golden.json"))  # A baseline without its settings: default 1.0
        assert golden(rgba("scene3", shifted), "game/menu", "native")["max_flip"] == 1.0

    # Replay refusals: an unbound depth state reports D3D11_DEFAULT (depth on), which only matters with a DSV bound
    default_depth = {"depth_stencil": {"state_bound": False, "depth_enable": True, "stencil_enable": False}}
    assert replay_refusals(default_depth) == []
    assert replay_refusals({**default_depth, "dsv": {}}) == ["depth/stencil test"]
    assert replay_refusals({"dsv": {}, "depth_stencil": {"state_bound": True, "depth_enable": False, "stencil_enable": False}}) == []
    scissored = {"rasterizer": {"scissor_enable": True}, "rtvs": [{"slot": 0, "view_size": [64, 32, 1]}]}
    assert replay_refusals({**scissored, "scissor_rects": [[0, 0, 64, 32]]}) == []
    assert replay_refusals({**scissored, "scissor_rects": [[0, 0, 64, 16]]}) == ["scissor"]
    assert replay_refusals(scissored) == ["scissor"]

    # capture_pass keeps an existing case unless told to overwrite it (backend stubbed, refused before any readback)
    global backend, REPLAY_ROOT
    real_backend, REPLAY_ROOT = backend, os.path.join(root, "cases")

    class StubBackend:
        def call(self, name, args):
            return {"trace_get": {"ok": True, "stage": "PS", "custom_shader": {"is_hlsl": True, "file": os.path.abspath(__file__)}},
                    "get_settings": {"ok": True, "compile_defines": {}}}[name]

    backend = StubBackend()
    os.makedirs(os.path.join(REPLAY_ROOT, "game", "pass"))
    open(os.path.join(REPLAY_ROOT, "game", "pass", "case.json"), "w").close()
    assert "already holds" in capture_pass({}, 0, "game/pass")["error"]
    assert "letters, digits" in capture_pass({}, 0, "game/../pass")["error"]
    backend = real_backend

    # Pruning: oldest first down to the cap, whole triples, never young files, traces or names the backend doesn't write
    readbacks = os.path.join(root, "readbacks")

    def aged(name, days, size=100):
        path = os.path.join(readbacks, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(bytes(size))
        os.utime(path, (time.time() - days * 86400,) * 2)

    for name, days in (("old_p1_f1", 5), ("sub/older_p1_f2", 6), ("mid_p1_f3", 3), ("young_p1_f4", 0.5)):
        for extension in (".bin", ".json", ".png"):
            aged(name + extension, days)
    aged("traces/x_p1_f1.bin", 9)
    aged("mine.bin", 9)
    assert prune_readbacks(readbacks, 600, 86400) == (2, 600)
    left = {os.path.relpath(os.path.join(d, f), readbacks).replace("\\", "/") for d, _, fs in os.walk(readbacks) for f in fs}
    kept = {f"{n}{e}" for n in ("mid_p1_f3", "young_p1_f4") for e in (".bin", ".json", ".png")} | {"traces/x_p1_f1.bin", "mine.bin"}
    assert left == kept, left
    assert prune_readbacks(readbacks, 0, 86400) == (1, 300)  # The young one stays over the cap

    test_pixels(root)
    test_compression(root)
    test_ab_and_sweep(root)
    test_cancel()
    test_both_builds(root)
    shutil.rmtree(root)

    assert {"luma_ab", "luma_perf", "luma_golden"} <= TOOL_PROPERTIES.keys() and len(INSTRUCTIONS) <= 2048, len(INSTRUCTIONS)
    undescribed = [(t["name"], k) for t in TOOLS for k, v in t["inputSchema"]["properties"].items() if "description" not in v]
    assert not undescribed, undescribed
    reply = json.loads(dispatch("tools/call", {"name": "luma_list_games", "arguments": {"bogus": 1}})["content"][0]["text"])
    assert reply["ignored_args"] == ["bogus"], reply
    print("self test passed")


def main():
    if "--self-test" in sys.argv:
        self_test()
        return

    # Read on a thread, so a cancellation gets through while a call waits for the game
    requests, cancelled_ids, lock = queue.Queue(), set(), threading.Lock()
    running_id, closed = None, False

    def read_requests():
        nonlocal closed
        try:
            for line in sys.stdin.buffer:
                if not line.strip():
                    continue
                message = json.loads(line)
                if "id" in message:
                    requests.put(message)
                elif message.get("method") == "notifications/cancelled":
                    request_id = (message.get("params") or {}).get("requestId")
                    with lock:
                        cancelled_ids.add(request_id)
                        if request_id == running_id:
                            backend.cancel()
        finally:  # The session ended: don't keep the game busy for it
            with lock:
                closed = True
                backend.cancel()
            requests.put(None)

    threading.Thread(target=read_requests, daemon=True).start()
    maintain_readbacks()
    last_prune = time.monotonic()
    while (message := requests.get()) is not None:
        with lock:
            if message["id"] in cancelled_ids:
                continue
            running_id = message["id"]
            backend.cancelled = closed
        try:
            response = {"jsonrpc": "2.0", "id": message["id"], "result": handle(message)}
        except Exception as e:  # Report every failure to the client instead of dying
            code, data = (e.code, e.data) if isinstance(e, RpcError) else (-32603, None)
            error = {"code": code, "message": str(e)}
            if data is not None:
                error["data"] = data
            response = {"jsonrpc": "2.0", "id": message["id"], "error": error}
        with lock:
            running_id = None
            if message["id"] in cancelled_ids:  # The client no longer expects an answer
                continue
        sys.stdout.buffer.write(json.dumps(response).encode() + b"\n")
        sys.stdout.buffer.flush()
        if message.get("method") == "tools/call" and time.monotonic() - last_prune > PRUNE_INTERVAL_S:
            maintain_readbacks()
            last_prune = time.monotonic()


if __name__ == "__main__":
    main()
