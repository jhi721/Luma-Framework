#include "Includes/Color/Color.hlsl"
#include "Includes/Core/Math.hlsl"

// Luma TAA: temporal anti-aliasing resolve, native or upscaling ("TAA_UPSCALE"), for games without usable TAA or as a
// vendor-agnostic alternative to DLAA and FSR Native AA. Components and the sources of their ideas:
// - bicubic history: MJP's Catmull-Rom with the 5 taps of Jimenez (SIGGRAPH 2016), renormalized; an exact 4x4 for the
//   2x2 history
// - motion vector of the closest 3x3 depth (Karis, SIGGRAPH 2014)
// - rounded 3x3 + cross box, history clipped toward its clamped average (Playdead's INSIDE)
// - linear blend, which keeps the energy of HDR highlights
// - accumulated weight 1 / (2 - w) (MiniEngine), capped by the resampling blur (Yang et al., SIGGRAPH Asia 2009)
// - thin feature lock, reactive mask, deringing of the 2x2 history and a depth clip (AMD FSR 2)
// - the 2x2 history (Unreal Engine's TSR, ideas only, no Unreal Engine code)
//
// Inputs follow "SR::DrawInputs" and "SR::DrawParams": device depth, motion vectors that "MotionVectorScale" turns into
// pixels (previous = current + mv), linear BT.709 color (scRGB is fine). The history is a Luma owned RGBA16F texture:
// rgb is linear color, alpha the accumulated weight; 2x2 the render resolution from High quality.
//
// MIT License. Copyright (c) 2026 Hlib Omelchenko. Parts are derived from third party code, also under the MIT License:
// - "SampleHistory" and "BicubicWeights": MJP's "SampleTextureCatmullRom". Copyright (c) 2019 MJP
// - "ClipToBox" and the rounded box: Playdead's "temporal". Copyright (c) 2015 Playdead
// - the weight rcp(2 - w): Microsoft MiniEngine's "TemporalBlendCS.hlsl". Copyright (c) 2015 Microsoft
// - the depth clip: AMD FidelityFX FSR 2. Copyright (c) 2022-2023 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
// Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
// WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

// Quality levels. 0 is Low: a 3x3 box, the closest depth of the cross and a bilinear history. 1 is Medium, which adds
// the 5-tap bicubic history, the closest depth of the full 3x3, the reactive mask, the depth clip against the previous
// frame's depth, the history resurrection and the repeated sample check. 2 is High, which adds the 2x2 history.
#ifndef TAA_QUALITY
#define TAA_QUALITY 2
#endif
// Upper bound of the history weight: at least 4% of every frame is kept (an effective window of ~25 frames), which
// bounds lag on lighting and shading changes that the neighborhood box can't catch.
#ifndef TAA_MAX_HISTORY_WEIGHT
#define TAA_MAX_HISTORY_WEIGHT 0.96
#endif
// Resampling the history at a fractional position blurs it every frame, by an amount set by the fractional part of the
// displacement (none at whole pixels, most at half pixels), not by the speed. The history weight is capped at
// tolerance / (tolerance + blur) so that blur stays bounded (Yang et al. 2009). The cap applies to this frame only: the
// accumulated weight keeps converging to it, so motion never compounds into the stored weight.
#ifndef TAA_RESAMPLING_BLUR_TOLERANCE
#define TAA_RESAMPLING_BLUR_TOLERANCE 0.4
#endif
// Depth clip, from Medium quality: a disocclusion is where this frame's closest 3x3 depth is farther than the previous
// frame's farthest 3x3 depth at the reprojected pixel (see "PreviousLock"). Comparing the closest against the farthest
// ignores a near feature that the jitter hits on some frames only, as it never fills a whole 3x3, but it misses the
// outermost pixel of a disoccluded band. The two depths are a frame apart, so a surface that recedes (a camera moving
// back) separates too: the history is scaled by (tolerance * depth / separation) to the power
// "TAA_PREVIOUS_DEPTH_POWER", with a tolerance above any plausible recession per frame.
// A surface can't recede in a pixel that doesn't move, so there the tolerance is "TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE"
// (above the stored depth's steps of 2^-7), back to the full one at "TAA_PREVIOUS_DEPTH_STATIC_SPEED" pixels per frame.
// With the full one, an object that uncovered a surface less than 15% of its depth behind it (a character by a wall)
// left its history there, which took twice the frames to fade where the neighborhood box contained its color.
// "TAA_BORROWED_MOTION" and "TAA_RESURRECT" use the static tolerance as their "same surface" test too.
#ifndef TAA_PREVIOUS_DEPTH_CLIP
#define TAA_PREVIOUS_DEPTH_CLIP (TAA_QUALITY >= 1)
#endif
#ifndef TAA_PREVIOUS_DEPTH_TOLERANCE
#define TAA_PREVIOUS_DEPTH_TOLERANCE 0.15
#endif
#ifndef TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE
#define TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE 0.02
#endif
#ifndef TAA_PREVIOUS_DEPTH_STATIC_SPEED
#define TAA_PREVIOUS_DEPTH_STATIC_SPEED 1.0
#endif
#ifndef TAA_PREVIOUS_DEPTH_POWER
#define TAA_PREVIOUS_DEPTH_POWER 3.0
#endif
// Moving edge rejection. A pixel next to a nearer surface takes that surface's motion (the closest depth's), so its
// history travels along the surface's edge. Once the surface has moved on, that history shows another place of the
// background, or the surface itself where its edge covered the pixel. The depth clip keeps it, as the previous frame's
// 3x3 already held the background, and inside the box it fades over the whole history window.
// So a pixel records in the lock texture's top bit whether its 3x3 held a moving edge: the closest depth's motion
// differed from its own by more than "TAA_BORROWED_MOTION" pixels, or it moved faster than that with a depth step in
// the 3x3. Its history is rejected on the first frame the nearer side has left the 3x3 (the closest depth has reached
// the previous farthest one), so a camera that stops rejects nothing. Below that speed the history is off by less than
// the jitter, and a sub-pixel wire that the jitter hits on some frames only would reject the pixels around it every
// other frame.
// This is for static pixels only and fades out by "TAA_BORROWED_STATIC_SPEED" pixels per frame. In motion the
// resampling cap replaces the history within a few frames anyway, and a restart costs more than it gains.
// In our tests the background behind an object at 1 pixel per frame was still unconverged 16-31 frames after it passed,
// and converges within 8-15 with this. 0 disables it.
#ifndef TAA_BORROWED_MOTION
#define TAA_BORROWED_MOTION 0.5
#endif
#ifndef TAA_BORROWED_STATIC_SPEED
#define TAA_BORROWED_STATIC_SPEED 1.0
#endif
// History resurrection (an idea of Unreal Engine's TSR): a rejected history restarts from one noisy sample, although
// the surface behind an object was resolved before the object covered it. "Resurrection" keeps, per pixel, the last
// color it resolved while still, and its depth.
// Only pixels that are still, outside the reactive mask and with "TAA_RESURRECT_MIN_FRAMES" frames of history write
// their entry, so nothing is reprojected. They do it in place every "TAA_RESURRECT_PERIOD" frames (thread groups take
// turns). A moving pixel clears its entry on its turn, unless something nearer covers it (the object passing by).
// Where a still pixel's history is rejected and the entry's depth is the 3x3's closest again, the entry replaces the
// history, worth "TAA_RESURRECT_FRAMES" frames. The neighborhood box clips an entry that went stale (a light that
// changed behind the object), so it is trusted less by the share of its level that is clipped, and not at all past
// "TAA_RESURRECT_CLIP_TOLERANCE". Without this, a flashing surface behind the object recovered slower than with no
// layer.
// In our tests the pixels an object just uncovered shake half as much from frame to frame, and are closer to the
// reference. The writes are the whole GPU cost: a period of 8 gave the same quality at twice the cost, and 32 gained
// less.
// It's off when upscaling, as we haven't measured it there. Core makes the layer for the same levels
// ("LumaTaa::HasResurrection").
#ifndef TAA_RESURRECT
#define TAA_RESURRECT (TAA_PREVIOUS_DEPTH_CLIP && !TAA_UPSCALE)
#endif
#ifndef TAA_RESURRECT_MAX_SPEED
#define TAA_RESURRECT_MAX_SPEED 0.1
#endif
#ifndef TAA_RESURRECT_PERIOD
#define TAA_RESURRECT_PERIOD 16
#endif
#ifndef TAA_RESURRECT_MIN_FRAMES
#define TAA_RESURRECT_MIN_FRAMES 8.0
#endif
#ifndef TAA_RESURRECT_FRAMES
#define TAA_RESURRECT_FRAMES 8.0
#endif
#ifndef TAA_RESURRECT_CLIP_TOLERANCE
#define TAA_RESURRECT_CLIP_TOLERANCE 0.25
#endif
// The jitter's period in frames at native resolution. Must match Core's "LumaTaa::JITTER_PHASES"
#ifndef TAA_JITTER_PHASES
#define TAA_JITTER_PHASES 8
#endif
// Thin feature lock: the neighborhood box is built from the current frame only, so a sub-pixel feature (a highlight, a
// wire) that this frame's jitter missed is clipped out of the history, twinkles and loses energy.
// A pixel is a thin feature (AMD FSR 2's test, on relative luminance) where every neighbor that isn't within
// "TAA_LOCK_SIMILAR" times its luminance is "TAA_LOCK_RATIO" times darker (a bright feature) or brighter (a dark one),
// and no 2x2 block around it is all similar (a line passes, a surface's edge doesn't).
// The lock lasts "TAA_LOCK_FRAMES" frames (the jitter period, so a feature hit once per cycle stays locked; 15 at most)
// and is reprojected with the history. It keeps the level its pixel resolved to on the hit, as a ratio to the surround:
// the darkest neighbor that isn't similar for a bright feature, the brightest for a dark one.
// On frames whose sample misses the feature, that sample is the surround, and the box is extended on the feature's side
// as far as the ratio times it. The history a hit left passes, a change on the other side still clips it, and a light
// that dims the feature with its surround takes the locked history down too. With the feature's relative luminance
// instead, a flashing text panel kept its lit glyphs for the lock's 8 frames.
// Past "TAA_LOCK_MAX_SURROUND_RATIO" the surround is near black and its samples are noise, so the level is kept as a
// relative luminance. Otherwise the test and the level are ratios, and don't depend on the input's units or exposure.
// Only pixels under "TAA_LOCK_MAX_SPEED" pixels per frame create, use or keep a lock: a moving feature uncovers
// background whose reprojection lands on its old lock, and unclipped history would trail behind it.
// In our tests, without the lock static specular aliasing scored 2x worse, and static railings and HDR glints were
// worse at every level.
#ifndef TAA_LOCK
#define TAA_LOCK 1
#endif
#ifndef TAA_LOCK_RATIO
#define TAA_LOCK_RATIO 2.0
#endif
#ifndef TAA_LOCK_SIMILAR
#define TAA_LOCK_SIMILAR 1.25
#endif
#ifndef TAA_LOCK_FRAMES
#define TAA_LOCK_FRAMES TAA_JITTER_PHASES
#endif
#if TAA_LOCK_FRAMES > 15
#error "TAA_LOCK_FRAMES" is kept in 4 bits of the lock texture
#endif
#ifndef TAA_LOCK_MAX_SURROUND_RATIO
#define TAA_LOCK_MAX_SURROUND_RATIO 256.0
#endif
#ifndef TAA_LOCK_MAX_SPEED
#define TAA_LOCK_MAX_SPEED 0.1
#endif
// Repeated sample check: on a still pixel only the jitter changes the sample, which the neighborhood box and the
// history's short window turn into flicker. The jitter repeats every "TAA_JITTER_PHASES" frames, so a sample that equals
// the one from a period ago changed with the jitter alone, while a light, a shadow or a particle without motion vectors
// changes that one too.
// Each pixel keeps a weighted sum of its linear RGB and its streak of repeated samples in "OutputSample". Three sets of
// weights, each leaning on one channel, take turns within the period, so a change that one of them misses ends the streak
// a frame or two later. With the relative luminance alone, a sign going from red to green at the same luminance kept its
// old color for the whole window.
// After a whole repeated period, the box is opened to the history, and the history's weight cap follows the least number
// of frames known to show this content, as a cap that rises at once averages in older frames. It goes up to
// "TAA_REPEAT_MAX_HISTORY_WEIGHT", at about which the RGBA16F history stops converging.
// Note that a single sample that doesn't repeat ends the streak. Film grain that differs per channel starts and breaks
// streaks from about 1%, which can flicker up to a fifth more than without the check. The relative tolerance,
// "TAA_REPEAT_TOLERANCE", can't be much higher either, 0.1 let slow changes pass as repeated.
// This is for native resolution only, as the jitter's period is longer when upscaling. Core makes the textures for the
// same levels ("LumaTaa::HasRepeatCheck") and sets "TAA_FLAG_REPEAT_CHECK" on frames whose jitter did repeat.
#ifndef TAA_REPEAT_CHECK
#define TAA_REPEAT_CHECK (TAA_QUALITY >= 1 && !TAA_UPSCALE)
#endif
#if TAA_JITTER_PHASES > 14
#error The streak of "TAA_REPEAT_CHECK" counts past the jitter's period in 4 bits
#endif
#ifndef TAA_REPEAT_TOLERANCE
#define TAA_REPEAT_TOLERANCE 0.02
#endif
#ifndef TAA_REPEAT_MAX_SPEED
#define TAA_REPEAT_MAX_SPEED 0.1
#endif
#ifndef TAA_REPEAT_MAX_HISTORY_WEIGHT
#define TAA_REPEAT_MAX_HISTORY_WEIGHT 0.985
#endif
// Highlight limit, an option ("TAA_FLAG_HIGHLIGHT_LIMIT"): a highlight thinner than a pixel is hit by the jitter on some
// frames only, and the brighter it is, the more its pixel flickers. A sample over "TAA_HIGHLIGHT_LIMIT_RATIO" times its
// surround is dimmed before the blend, which trades some of the highlight's energy for a smaller swing.
// The surround is the brightest of the four 2x2 blocks that hold the pixel, each taken at its darkest neighbor: a surface
// or its edge fills one of them and isn't dimmed, a line or a dot fills none. It's in max channel and scales the whole color,
// which keeps the hue, and it only compares ratios, so it doesn't depend on the exposure.
// The excess over the ratio is raised to 1 - "TAA_HIGHLIGHT_LIMIT_POWER" (1 is a hard limit), and a sample never goes below
// "TAA_HIGHLIGHT_LIMIT_MIN_SCALE" of itself, which bounds the loss over a black surround.
// The neighborhood box, the lock's test and the repeated sample check still take the game's own sample. This is for native
// resolution only: when upscaling, the sample of an output pixel can be a neighbor's.
#ifndef TAA_HIGHLIGHT_LIMIT
#define TAA_HIGHLIGHT_LIMIT (!TAA_UPSCALE)
#endif
#ifndef TAA_HIGHLIGHT_LIMIT_RATIO
#define TAA_HIGHLIGHT_LIMIT_RATIO 2.0
#endif
#ifndef TAA_HIGHLIGHT_LIMIT_POWER
#define TAA_HIGHLIGHT_LIMIT_POWER 0.5
#endif
#ifndef TAA_HIGHLIGHT_LIMIT_MIN_SCALE
#define TAA_HIGHLIGHT_LIMIT_MIN_SCALE 0.4
#endif
// Temporal upscaling (TAAU): the inputs are at "RenderResolution", while the history, the per pixel states and the
// output are at "OutputResolution", with one thread per output pixel. Each output pixel takes this frame's sample only
// when it fell inside it (the box splat of the 2x history, at the output pixel's size), otherwise a jitter-aware
// Gaussian of the 3x3 render pixels ("TAA_UPSCALE_SIGMA" output pixels, weighted by "TAA_UPSCALE_FALLBACK_WEIGHT").
// The history weight caps are scaled by the share of frames in which an output pixel receives a sample (render /
// output pixel area).
#ifndef TAA_UPSCALE
#define TAA_UPSCALE 0
#endif
// Dynamic resolution, only with "TAA_UPSCALE": the render resolution changes between draws, in inputs that can be larger.
// The history and the lock texture are at the output resolution, so they stay good across a change.
#ifndef TAA_RENDER_SUBRECT
#define TAA_RENDER_SUBRECT 0
#endif
// An output pixel without a sample this frame still takes the Gaussian estimate, at this weight times its nearest
// sample's Gaussian weight. This leaves fewer frames without any current information in motion, at the cost of a little
// sharpness.
#ifndef TAA_UPSCALE_FALLBACK_WEIGHT
#define TAA_UPSCALE_FALLBACK_WEIGHT 0.5
#endif
// The upscaled history's resampling blur tolerance, in output pixels (the 2x history's is 0.2)
#ifndef TAA_UPSCALE_BLUR_TOLERANCE
#define TAA_UPSCALE_BLUR_TOLERANCE 0.4
#endif
#ifndef TAA_UPSCALE_SIGMA
#define TAA_UPSCALE_SIGMA 0.5
#endif
// Sparse sampling (AMD FSR 2/3 upscaler ideas): from an upscale ratio of "TAA_UPSCALE_SPARSE_FULL" (faded in from
// "TAA_UPSCALE_SPARSE_START"), an output pixel gets its own sample too rarely for the box splat and the per sample cap:
// - each render sample of the 3x3 is weighted by a Lanczos 2 of its distance in output pixels (times
//   "TAA_UPSCALE_LANCZOS_SCALE", narrower below 2x), normalized by the kernel's integral (0.74) so a frame weighs as much
//   as the box splat on average, and clamped to the neighborhood box (deringing);
// - static pixels keep a history cap per output pixel instead of per sample, returning to the per sample cap at
//   "TAA_UPSCALE_STATIC_SPEED" output pixels per frame.
// In our tests this scored better at 2x and 3x on the training and validation scenes (box reference and FLIP) and 1-2%
// worse on the stress ones. At 1.5x the box score got worse (more flicker), so it's left out there. Low quality keeps
// the box splat, as its FLIP got worse.
#ifndef TAA_UPSCALE_SPARSE
#define TAA_UPSCALE_SPARSE (TAA_QUALITY >= 1)
#endif
#ifndef TAA_UPSCALE_SPARSE_START
#define TAA_UPSCALE_SPARSE_START 1.5
#endif
#ifndef TAA_UPSCALE_SPARSE_FULL
#define TAA_UPSCALE_SPARSE_FULL 2.0
#endif
#ifndef TAA_UPSCALE_LANCZOS_SCALE
#define TAA_UPSCALE_LANCZOS_SCALE 1.25
#endif
#ifndef TAA_UPSCALE_STATIC_SPEED
#define TAA_UPSCALE_STATIC_SPEED 1.0
#endif
// History at 2x2 the render resolution (UE TSR's "r.TSR.History.ScreenPercentage" 200), from High quality: repeated
// reprojection blurs it far less. Each thread resolves its pixel's 4 history texels and outputs their mean. A texel
// takes this frame's sample only when it fell in its quarter pixel. This is a box splat, so the mean of the 4 texels
// converges to the pixel's box filter. A texel without a sample falls back to a jitter-aware Gaussian of the 3x3 (sigma
// "TAA_HISTORY_2X_SIGMA" render pixels), but only where its history is rejected or under the reactive mask. Where the
// pixel's own sample is under the mask, its 4 texels move toward that Gaussian around the pixel center, as much as the
// mask: content without motion vectors makes per texel estimates from neighboring samples flicker. The mean of
// the 4 history texels is clipped, and the texels keep their deviations from it (the sub-pixel detail), scaled by the
// mean's clip factor. The history textures must match Core's "LumaTaa::HISTORY_2X_QUALITY".
#ifndef TAA_HISTORY_2X
#define TAA_HISTORY_2X (TAA_QUALITY >= 2 && !TAA_UPSCALE)
#endif
// Bicubic history sharpness c (Catmull-Rom is 0.5). A 2x history texel gets a sample every 4th frame but is resampled
// every frame, so it compounds its filter's response about 4x: there 0.6 kept the most texture detail in a pan but rang
// on alpha tested cutouts and sliding highlights in motion, and 0.4 lost detail.
#ifndef TAA_HISTORY_SHARPNESS
#define TAA_HISTORY_SHARPNESS 0.5
#endif
// The 2x history's resampling blur tolerance, in history texels, set to the best value in our tests. The render
// resolution history uses "TAA_RESAMPLING_BLUR_TOLERANCE".
#ifndef TAA_HISTORY_2X_BLUR_TOLERANCE
#define TAA_HISTORY_2X_BLUR_TOLERANCE 0.2
#endif
// Where the closest depth's motion (the one the history is reprojected with) isn't the pixel's own, one side's history is
// moved with the other side's motion, and the bicubic's overshoot there rings around HDR highlights. Such texels are
// clamped to their 2x2 nearest history texels (deringing, as AMD FSR 2 does for its Lanczos), fully from this motion
// difference in pixels per frame. The other histories don't need it: they clip each pixel, while the 2x one clips its
// texels' mean and keeps their deviations.
#ifndef TAA_HISTORY_2X_DERING_MOTION
#define TAA_HISTORY_2X_DERING_MOTION 0.1
#endif
// Share of frames in which a history texel receives a sample (1/4 for the box splat). The history weight caps are
// defined for a texel sampled every frame, so they are scaled by this to keep the same time constant for every texel.
#ifndef TAA_HISTORY_2X_RATE
#define TAA_HISTORY_2X_RATE 0.25
#endif
#ifndef TAA_HISTORY_2X_SIGMA
#define TAA_HISTORY_2X_SIGMA 0.3
#endif
// Under the reactive mask, a texel without a sample this frame also takes the Gaussian, with a weight of this value
// times the mask times the Gaussian's peak tap. The mask only lowers the history's cap, so such a texel would otherwise
// keep its history in full ("history / (history + 0)" is 1) until a sample lands in it, every 4th frame on average.
#ifndef TAA_HISTORY_2X_REACTIVE_FALLBACK
#define TAA_HISTORY_2X_REACTIVE_FALLBACK 0.25
#endif
// Under the reactive mask the masked pixel's Gaussian (see "TAA_HISTORY_2X") counts as a full sample in all 4 texels,
// weighted by the pixel's own mask: the fallback alone left the 3 texels without a sample at ~85% history under a
// faint mask (0.4), so blinking additive lights (Bayonetta's laser gates) blinked far less than in AMD FSR 3. 0 disables.
#ifndef TAA_HISTORY_2X_REACTIVE_SAMPLE
#define TAA_HISTORY_2X_REACTIVE_SAMPLE 1
#endif
// Deferred accumulation (AMD FSR 3.1's "fMinDisocclusionAccumulation" idea): a texel without a sample this frame whose
// history this frame holds less than "TAA_HISTORY_2X_DEFERRED_SAMPLES" samples (fresh after a rejection, such as content
// entering at the screen edge) also takes the Gaussian, with a weight of this value times the Gaussian's peak tap, fading
// out as its history reaches that many samples: the Gaussians of a few frames average out before its first samples land.
// Above ~0.25 samples it also fires in motion (the resampling cap goes down to 0.2 samples there) and blurs it. It costs
// a little FLIP around sub-pixel HDR glints on a dark background (their energy stays). 0 disables it.
#ifndef TAA_HISTORY_2X_DEFERRED
#define TAA_HISTORY_2X_DEFERRED 0.05
#endif
#ifndef TAA_HISTORY_2X_DEFERRED_SAMPLES
#define TAA_HISTORY_2X_DEFERRED_SAMPLES 0.25
#endif
// Reactive mask input (AMD FSR 2 semantics, t7), drawn for example by a game's alpha blended particles. Where it is
// set, the history weight cap is scaled by 1 - mask (with the mask capped at "TAA_REACTIVE_MAX"). It's only read when
// "TAA_FLAG_REACTIVE_MASK" says one is bound: loads from an unbound slot return 0 but aren't free (~0.15-0.2 ms at 4K
// on an RTX 4080 SUPER, against ~0.02 ms for a bound mask).
#ifndef TAA_REACTIVE
#define TAA_REACTIVE (TAA_QUALITY >= 1)
#endif
// The clip box shrinks towards the pixel's own color by its mask times this. The min/max box of a thin lit feature
// (a laser beam) reaches its dark neighbors, so it kept the dark history of a light that just turned on; AMD FSR 3.1's
// box (Gaussian weighted mean and deviation, scaled 3 -> 1 by the mask) stays around the center. 0 disables.
#ifndef TAA_REACTIVE_BOX_SHRINK
#define TAA_REACTIVE_BOX_SHRINK 1.0
#endif
#ifndef TAA_REACTIVE_MAX
#define TAA_REACTIVE_MAX 0.9
#endif

#define TAA_FLAG_RESET (1u << 0)
#define TAA_FLAG_INVERTED_DEPTH (1u << 1)
#define TAA_FLAG_REACTIVE_MASK (1u << 2)
#define TAA_FLAG_RESURRECTION (1u << 3)
#define TAA_FLAG_MOVING_EDGE (1u << 4)
#define TAA_FLAG_REPEAT_CHECK (1u << 5)
#define TAA_FLAG_HIGHLIGHT_LIMIT (1u << 6)

cbuffer LumaTAAData : register(b0)
{
   float2 RenderResolution;
   float2 InvRenderResolution;
   float2 MotionVectorScale;
   float2 DepthNearFar;
   uint Flags;
   float2 Jitter; // This frame's sample offset from the pixel center, in pixels
   uint FrameIndex; // Only used with "TAA_RESURRECT" and "TAA_REPEAT_CHECK"
   float2 OutputResolution; // Only used with "TAA_UPSCALE"
   float2 InvOutputResolution;
}

Texture2D<float3> SourceColor : register(t0);
Texture2D<float> DeviceDepth : register(t1);
Texture2D<float2> MotionVectors : register(t2);
Texture2D<float4> History : register(t3);
// The lock texture, alternating like the history: R32_UINT from Medium quality, R16_UINT at Low.
// - bits 0-3: the thin feature lock frames left (see "TAA_LOCK")
// - bit 4: whether the feature is a dark one
// - bit 5: whether its level is a relative luminance, otherwise it's a ratio to the surround
// - bits 6-15: the level, in 16 steps per stop
// - bits 16-30: the same bits of the 3x3's farthest linear depth as a float (see "TAA_PREVIOUS_DEPTH_CLIP")
// - bit 31: whether the 3x3 held a moving edge (see "TAA_BORROWED_MOTION")
Texture2D<uint> PreviousLock : register(t5);
#define TAA_LOCK_FRAMES_MASK 0xFu
#define TAA_LOCK_DARK_BIT (1u << 4)
#define TAA_LOCK_ABSOLUTE_BIT (1u << 5)
#define TAA_LOCK_LEVEL_SHIFT 6
// The top bits of a linear depth's float, as the lock texture and the resurrection layer keep one: relative steps of
// 2^-7, below "TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE". Its sign bit is free.
#define TAA_DEPTH_BITS 0x7FFF0000u
#define TAA_MOVING_EDGE_BIT (1u << 31)
#if TAA_REPEAT_CHECK
// "OutputSample" of "TAA_JITTER_PHASES" frames ago (the same jitter) and of the previous frame
Texture2D<uint> PeriodSample : register(t4);
Texture2D<uint> PreviousSample : register(t6);
#endif
// Optional reactive mask (AMD FSR 2's): 1 where the color has no matching motion vectors (particles, VFX). See
// "TAA_REACTIVE".
Texture2D<float> ReactiveMask : register(t7);

RWTexture2D<float4> OutputHistory : register(u0);
RWTexture2D<float4> OutputColor : register(u1);
#if TAA_RESURRECT
// One entry per pixel in rows, read and written in place (see "TAA_RESURRECT"): the color as 3 halves, then the 3x3's
// closest linear depth as bits 16-30 of its float (0 without an entry).
#ifdef __spirv__
RWTexture2D<uint2> Resurrection : register(u2); // The passes of Luma's Vulkan part write no buffers
#else
RWStructuredBuffer<uint2> Resurrection : register(u2);
#endif
#endif
RWTexture2D<uint> OutputLock : register(u3);
#if TAA_REPEAT_CHECK
// R16_UINT, see "TAA_REPEAT_CHECK":
// - bits 0-11: this frame's weighted sum of the linear RGB, a half without its sign and 3 lowest bits
// - bits 12-15: the streak of repeated samples, in frames up to "TAA_JITTER_PHASES" and in period starts past it
RWTexture2D<uint> OutputSample : register(u4);
#define TAA_SAMPLE_VALUE_MASK 0xFFFu
#define TAA_SAMPLE_STREAK_SHIFT 12
#endif

SamplerState LinearClampSampler : register(s0);

float LinearizeDepth(float device_depth)
{
   const float near = DepthNearFar.x;
   const float far = DepthNearFar.y;
   const bool inverted_depth = (Flags & TAA_FLAG_INVERTED_DEPTH) != 0;
   const float base = (inverted_depth ? near : far);
   const float slope = (inverted_depth ? (far - near) : (near - far));
   return near * far / (base + device_depth * slope);
}

// The 4 bilinear taps around "position" (pixels, texel centers at integer + 0.5): the top left texel and the
// fractional weights. Taps are "base + int2(tap & 1, tap >> 1)" with weight lerp(1 - f, f, offset) per axis.
void BilinearFootprint(float2 position, out int2 base, out float2 f)
{
   const float2 corner = position - 0.5;
   base = int2(floor(corner));
   f = corner - base;
}

// History weight cap for a displacement in history texels (see TAA_RESAMPLING_BLUR_TOLERANCE)
float ResamplingBlurCap(float2 displacement, float tolerance)
{
   const float2 fraction = frac(abs(displacement));
   const float resampling_blur = 0.5 * (fraction.x * (1.0 - fraction.x) + fraction.y * (1.0 - fraction.y));
   return tolerance / (tolerance + resampling_blur);
}

// Per axis weights of the 4 taps of a bicubic with sharpness "TAA_HISTORY_SHARPNESS" (a Keys cubic, a = -c), for a
// position "f" past the second tap (0-1)
void BicubicWeights(float2 f, out float2 w0, out float2 w1, out float2 w2, out float2 w3)
{
   const float c = TAA_HISTORY_SHARPNESS;
   w0 = f * (-c + f * (2.0 * c - c * f));
   w1 = 1.0 + f * f * (-(3.0 - c) + (2.0 - c) * f);
   w2 = f * (c + f * ((3.0 - 2.0 * c) - (2.0 - c) * f));
   w3 = f * f * (-c + c * f);
}

#if TAA_HISTORY_2X
// Jitter-aware Gaussian (sigma "TAA_HISTORY_2X_SIGMA" render pixels) of the 3x3 samples around "center" (render pixels),
// and its peak tap weight
float3 NeighborhoodGaussian(float3 neighborhood[9], int2 pixel, float2 center, out float peak)
{
   float3 sum = 0.0;
   float weight = 0.0;
   peak = 0.0;
   [unroll] for (int n = 0; n < 9; n++)
   {
      const float2 offset = pixel + float2(n % 3 - 1, n / 3 - 1) + 0.5 + Jitter - center;
      const float gauss = exp(-0.5 * dot(offset, offset) / (TAA_HISTORY_2X_SIGMA * TAA_HISTORY_2X_SIGMA));
      sum += neighborhood[n] * gauss;
      weight += gauss;
      peak = max(peak, gauss);
   }
   return sum / weight;
}
#endif

// Bilinear at Low quality, otherwise the 5-tap bicubic: MJP's 9-tap bilinear formulation without its 4 corner taps,
// renormalized (see the license notice at the top). "position" is in pixels, with texel centers at integer + 0.5.
float4 SampleHistory(float2 position, float2 inv_resolution)
{
#if TAA_QUALITY == 0
   return History.SampleLevel(LinearClampSampler, position * inv_resolution, 0);
#else
   const float2 texel_center = floor(position - 0.5) + 0.5;
   float2 w0, w1, w2, w3;
   BicubicWeights(position - texel_center, w0, w1, w2, w3);
   const float2 w12 = w1 + w2;
   const float2 uv0 = (texel_center - 1.0) * inv_resolution;
   const float2 uv3 = (texel_center + 2.0) * inv_resolution;
   const float2 uv12 = (texel_center + w2 / w12) * inv_resolution;
   float4 history = History.SampleLevel(LinearClampSampler, float2(uv12.x, uv0.y), 0) * (w12.x * w0.y);
   history += History.SampleLevel(LinearClampSampler, float2(uv0.x, uv12.y), 0) * (w0.x * w12.y);
   history += History.SampleLevel(LinearClampSampler, uv12, 0) * (w12.x * w12.y);
   history += History.SampleLevel(LinearClampSampler, float2(uv3.x, uv12.y), 0) * (w3.x * w12.y);
   history += History.SampleLevel(LinearClampSampler, float2(uv12.x, uv3.y), 0) * (w12.x * w3.y);
   // Without the corners the weights sum to 1 - (w0 + w3).x * (w0 + w3).y, 1.6% short at half a texel on both axes
   // (Catmull-Rom). Moving history loses that again every frame, in a pattern that follows the fractional position
   // (moire under a dolly) wherever the clip doesn't pull it back. The sum is 1 at whole texel offsets: static pixels
   // don't change.
   history /= 1.0 - (w0.x + w3.x) * (w0.y + w3.y);
   // The negative lobes can take the weight below 0 next to texels without history (upscaling)
   history.a = max(history.a, 0.0);
   return history;
#endif
}

// Makes the game's color and the resolved history finite RGBA16F values, per component. NaN and infinities become 0, as
// in UE's "MakeFinite" and HDRP's NaN killer (an infinity clamped to FLT16_MAX would leave a firefly that decays over
// ~100 frames). Finite values beyond the half range are clamped to it, negative ones are kept.
// The history would keep a NaN or an infinity forever (a lerp with a history weight of 0 still returns NaN, and an
// infinity times the bicubic's negative lobes becomes NaN), and its filtered reads spread it a pixel further every
// frame.
// "abs(x) <= FLT_MAX" is an ordered comparison, false for NaN, so fxc can't fold it as it does a bare "x == x". We
// avoid clamp(), as D3D min/max return the non-NaN operand (NaN would become -FLT16_MAX). This is for computed values
// and texture loads, a raw constant buffer read would need "IsNaN_Strict".
float ToHalfRange(float value)
{
   return ((abs(value) <= FLT16_MAX) ? value : ((abs(value) <= FLT_MAX) ? (sign(value) * FLT16_MAX) : 0.0));
}

float3 ToHalfRange(float3 color)
{
   // One test of the whole color and the guard behind a branch: faster than its select per channel
   [branch] if (!all(abs(color) <= FLT16_MAX))
   {
      color = select(abs(color) <= FLT16_MAX, color, select(abs(color) <= FLT_MAX, sign(color) * FLT16_MAX, 0.0));
   }
   return color;
}

// Moves "history" along the segment towards "target" until it is inside the box (Playdead "clip_aabb").
float3 ClipToBox(float3 history, float3 target, float3 box_min, float3 box_max)
{
   const float3 delta = history - target;
   const float3 limit = select(delta > 0.0, box_max - target, box_min - target);
   const float3 scale = select(abs(delta) > 1e-8, saturate(limit / delta), 1.0);
   return target + delta * min3(scale);
}

// Threads per group side (Core dispatches ceil(size / 8) groups per axis, see "LumaTaa.hpp")
#define TAA_GROUP_SIZE 8

#if TAA_HISTORY_2X
// The 2x history texels of a group's 5x5 blocks (see "main"). Pixels that share the group center's motion span 19 texels
// per axis (2 per pixel, plus the block); the rest is slack for motion that differs within the group. A larger tile was
// no faster: it takes L1 cache away (groupshared memory and L1 share the same storage).
#define HISTORY_TILE 20
groupshared float4 history_tile[HISTORY_TILE * HISTORY_TILE];

// A 2x history texel, clamped to the texture: from the group's tile when the pixel's whole block is in it. A branch per
// texel ran faster on D3D11 than one branch around two copies of the block (fewer registers).
float4 LoadHistory2x(bool from_tile, int2 texel, int2 tile_origin, int2 max_texel)
{
   float4 value;
   [branch] if (from_tile)
   {
      const int2 tile_texel = texel - tile_origin;
      value = history_tile[tile_texel.y * HISTORY_TILE + tile_texel.x];
   }
   else
   {
      value = History.Load(int3(clamp(texel, 0, max_texel), 0));
   }
   return value;
}
#endif

// This frame's colors, with their relative luminance, of the group's pixels and their 3x3 neighborhoods
#if TAA_UPSCALE
// A group's 8x8 output pixels fall in at most 8 render pixels per axis (9 with the rounding of their positions at a
// scale of ~1)
#define COLOR_TILE (TAA_GROUP_SIZE + 3)
#else
#define COLOR_TILE (TAA_GROUP_SIZE + 2)
groupshared float depth_tile[COLOR_TILE * COLOR_TILE];
#endif
groupshared float4 color_tile[COLOR_TILE * COLOR_TILE];

#if TAA_HIGHLIGHT_LIMIT
// What to scale the sample at "tile_center" of the color tile by (see "TAA_HIGHLIGHT_LIMIT")
float GetHighlightScale(int tile_center)
{
   float surround = 0.0;
   [unroll] for (int y = -1; y <= 1; y += 2)
   {
      [unroll] for (int x = -1; x <= 1; x += 2)
      {
         const float3 horizontal = color_tile[tile_center + x].rgb;
         const float3 vertical = color_tile[tile_center + y * COLOR_TILE].rgb;
         const float3 diagonal = color_tile[tile_center + y * COLOR_TILE + x].rgb;
         surround = max(surround, min3(max3(horizontal), max3(vertical), max3(diagonal)));
      }
   }
   const float limit = TAA_HIGHLIGHT_LIMIT_RATIO * surround;
   const float peak = max3(color_tile[tile_center].rgb);
   return ((peak > limit) ? max(pow(saturate(limit / peak), TAA_HIGHLIGHT_LIMIT_POWER), TAA_HIGHLIGHT_LIMIT_MIN_SCALE) : 1.0);
}
#endif

// The pixel of the 3x3 neighborhood (only its cross with "cross_only") with the closest device depth, that depth, and the
// farthest device depth: from the group's "depth_tile" around "tile_center", or gathered when upscaling
void FindClosestDepth(int2 pixel, int tile_center, int2 max_pixel, bool inverted_depth, bool cross_only, out float closest_depth,
   out int2 closest_pixel, out float farthest_depth)
{
   closest_depth = (inverted_depth ? 0.0 : 1.0);
   farthest_depth = (inverted_depth ? 1.0 : 0.0);
   int2 closest_offset = 0;
#if TAA_UPSCALE
   // Four 2x2 gathers (the 4x4 texels around the 3x3) instead of 9 loads: one texture instruction per 4 texels. Quad q's top
   // left texel is at offset -1 + 2 * (q & 1, q >> 1); clamp addressing returns the same edge texels as the clamped loads
   // at the texture edge (the render edge on the top and left, even with a larger depth texture under render scale).
   // On a render sub-rect's right and bottom edge the gather reads texel max_pixel + 1, outside the render area: skipped with
   // "TAA_RENDER_SUBRECT".
   // The cross doesn't reach the bottom right quad.
   float depth_width, depth_height;
   DeviceDepth.GetDimensions(depth_width, depth_height);
   const float2 inv_depth_size = 1.0 / float2(depth_width, depth_height);
   float4 quads[4];
   [unroll] for (int quad = 0; quad < 4; quad++)
   {
      quads[quad] = ((cross_only && quad == 3) ? 0.0 : DeviceDepth.GatherRed(LinearClampSampler, (pixel + int2(quad & 1, quad >> 1) * 2) * inv_depth_size));
   }
#endif
   [unroll] for (int y = -1; y <= 1; y++)
   {
      [unroll] for (int x = -1; x <= 1; x++)
      {
         if (cross_only && x != 0 && y != 0)
         {
            continue;
         }
#if TAA_UPSCALE && TAA_RENDER_SUBRECT
         // A clamped load would repeat a texel of the 3x3 there
         if (any(pixel + int2(x, y) > max_pixel))
         {
            continue;
         }
#endif
#if TAA_UPSCALE
         // Gather order: x bottom left, y bottom right, z top right, w top left
         const int2 offset = int2(x, y) + 1;
         const int2 in_quad = offset & 1;
         const float4 texels = quads[(offset.x >> 1) + (offset.y >> 1) * 2];
         const float depth = (in_quad.y ? (in_quad.x ? texels.y : texels.x) : (in_quad.x ? texels.z : texels.w));
#else
         const float depth = depth_tile[tile_center + y * COLOR_TILE + x];
#endif
         if (inverted_depth ? (depth > closest_depth) : (depth < closest_depth))
         {
            closest_depth = depth;
            closest_offset = int2(x, y);
         }
         farthest_depth = (inverted_depth ? min(farthest_depth, depth) : max(farthest_depth, depth));
      }
   }
   closest_pixel = clamp(pixel + closest_offset, 0, max_pixel);
}

#if !TAA_UPSCALE && !TAA_HISTORY_2X
// Groups are resolved in columns this many groups wide, top to bottom, rather than in full rows: past 1080p a row of the
// screen moves more bytes than the GPU's L2 keeps until the next row reads the same texels again (NVIDIA's "Optimizing
// Compute Shaders for L2 Locality using Thread-Group ID Swizzling"). Not at High: up to 45% slower there, about 10% of it
// from the pixel no longer being the thread's id.
#define TAA_GROUP_COLUMN 16.0
#ifndef TAA_GROUP_COLUMN_MIN_PIXELS
#define TAA_GROUP_COLUMN_MIN_PIXELS (1920.0 * 1080.0)
#endif
int2 OrderGroup(uint2 group_id)
{
   int2 group = group_id;
   [branch] if (RenderResolution.x * RenderResolution.y > TAA_GROUP_COLUMN_MIN_PIXELS)
   {
      // The + 0.5 keeps each floor right whichever way the division rounds
      const float2 grid = ceil(RenderResolution / TAA_GROUP_SIZE);
      const float index = group_id.y * grid.x + group_id.x;
      const float column = floor((index + 0.5) / (TAA_GROUP_COLUMN * grid.y));
      const float column_index = index - column * TAA_GROUP_COLUMN * grid.y;
      const float column_width = min(TAA_GROUP_COLUMN, grid.x - column * TAA_GROUP_COLUMN); // The last one may be narrower
      const float row = floor((column_index + 0.5) / column_width);
      group = int2(column * TAA_GROUP_COLUMN + column_index - row * column_width, row);
   }
   return group;
}
#endif

// clang-format off
[numthreads(TAA_GROUP_SIZE, TAA_GROUP_SIZE, 1)]
void main(uint3 dispatch_thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID, uint group_index : SV_GroupIndex)
// clang-format on
{
#if TAA_UPSCALE
   // The group shares its colors, so every thread reaches the barrier: threads past the edge resolve the edge pixel again
   // and write the same values
   const int2 output_pixel = min(int2(dispatch_thread_id.xy), int2(OutputResolution) - 1);
   const float2 render_scale = OutputResolution * InvRenderResolution; // Output pixels per render pixel
   // The output pixel's center in render pixels, and the render pixel it falls in
   const float2 sample_center = (output_pixel + 0.5) / render_scale;
   const int2 pixel = min(int2(sample_center), int2(RenderResolution) - 1);
#elif TAA_HISTORY_2X
   // The group shares its tiles, so every thread reaches the barrier. A thread past the edge goes on with its own
   // pixel: its loads are clamped or read zeros, and its stores are dropped or skipped. If it resolved the edge pixel
   // again, it would race with that pixel's thread on the resurrection entry, read and written in place.
   const int2 group = group_id.xy;
   const int2 pixel = dispatch_thread_id.xy;
#else
   // A thread past the edge returns after the barrier
   const int2 group = OrderGroup(group_id.xy);
   const int2 pixel = group * TAA_GROUP_SIZE + int2(group_thread_id.xy);
#endif

   const int2 max_pixel = int2(RenderResolution) - 1;
   const bool inverted_depth = (Flags & TAA_FLAG_INVERTED_DEPTH) != 0;

#if TAA_HISTORY_2X
   // The 5x5 blocks of the 2x history read below overlap, and their 25 loads per pixel go through the texture pipe that
   // bounds High. So the group loads their usual area once into "history_tile", from where the block of the group's
   // center pixel starts (2 texels per pixel after its first pixel's), minus half the slack.
   const int2 max_texel = int2(RenderResolution) * 2 - 1;
   const int2 group_center = min(group * TAA_GROUP_SIZE + TAA_GROUP_SIZE / 2, max_pixel);
   int2 center_block_base;
   float2 center_block_fraction;
   BilinearFootprint((group_center + 0.25 + MotionVectors.Load(int3(group_center, 0)) * MotionVectorScale) * 2.0, center_block_base, center_block_fraction);
   const int2 tile_origin = center_block_base - 1 - TAA_GROUP_SIZE - (HISTORY_TILE - 19) / 2;
   [unroll] for (uint tile_load = 0; tile_load * TAA_GROUP_SIZE * TAA_GROUP_SIZE < HISTORY_TILE * HISTORY_TILE; tile_load++)
   {
      const uint tile_index = group_index + tile_load * TAA_GROUP_SIZE * TAA_GROUP_SIZE;
      if (tile_index < HISTORY_TILE * HISTORY_TILE)
      {
         history_tile[tile_index] = History.Load(int3(clamp(tile_origin + int2(tile_index % HISTORY_TILE, tile_index / HISTORY_TILE), 0, max_texel), 0));
      }
   }
#endif

   // The 3x3 neighborhoods of the group's threads overlap: their colors (and natively depths) are loaded once into the
   // tiles, from this render pixel on (that of the group's first thread, minus the 3x3's border)
#if TAA_UPSCALE
   const int2 color_tile_origin = min(int2((int2(group_id.xy) * TAA_GROUP_SIZE + 0.5) / render_scale), max_pixel) - 1;
#else
   const int2 color_tile_origin = group * TAA_GROUP_SIZE - 1;
#endif
   [unroll] for (uint color_load = 0; color_load * TAA_GROUP_SIZE * TAA_GROUP_SIZE < COLOR_TILE * COLOR_TILE; color_load++)
   {
      const uint color_index = group_index + color_load * TAA_GROUP_SIZE * TAA_GROUP_SIZE;
      if (color_index < COLOR_TILE * COLOR_TILE)
      {
         const int3 tile_pixel = int3(clamp(color_tile_origin + int2(color_index % COLOR_TILE, color_index / COLOR_TILE), 0, max_pixel), 0);
         const float3 color = ToHalfRange(SourceColor.Load(tile_pixel));
         color_tile[color_index] = float4(color, dot(color, Rec709_Luminance));
#if !TAA_UPSCALE
         depth_tile[color_index] = DeviceDepth.Load(tile_pixel);
#endif
      }
   }
   GroupMemoryBarrierWithGroupSync();
#if !TAA_UPSCALE && !TAA_HISTORY_2X
   // A thread past the edge: its stores could land in an output larger than the render resolution. High goes without
   // this, as the return cost up to 0.14 ms at 4K there.
   if (any(pixel >= int2(RenderResolution)))
      return;
#endif
   const int color_tile_center = (pixel.y - color_tile_origin.y) * COLOR_TILE + (pixel.x - color_tile_origin.x);

   float closest_depth;
   int2 closest_pixel;
   float farthest_depth;
   // At Low quality only the cross is searched
   FindClosestDepth(pixel, color_tile_center, max_pixel, inverted_depth, TAA_QUALITY == 0, closest_depth, closest_pixel, farthest_depth);
   const float2 motion = MotionVectors.Load(int3(closest_pixel, 0)) * MotionVectorScale;
   const float speed = length(motion);
   const float2 own_motion = MotionVectors.Load(int3(pixel, 0)) * MotionVectorScale; // "motion" may be a neighbor's
#if TAA_UPSCALE
   const float2 history_position = sample_center + motion;
#else
   const float2 history_position = pixel + 0.5 + motion;
#endif
   const bool offscreen = any(history_position < 0.0) || any(history_position >= RenderResolution);
   // The lock state is reprojected with the nearest texel, at the output resolution when upscaling
#if TAA_UPSCALE
   const int2 state_pixel = output_pixel;
   const float2 state_history_position = history_position * render_scale;
   const bool state_offscreen = any(state_history_position < 0.0) || any(state_history_position >= OutputResolution);
#else
   const int2 state_pixel = pixel;
   const float2 state_history_position = history_position;
   const bool state_offscreen = offscreen;
#endif
   const bool has_previous_state = !state_offscreen && !(Flags & TAA_FLAG_RESET);
   const uint previous_lock_word = (has_previous_state ? PreviousLock.Load(int3(floor(state_history_position), 0)) : 0);

   // The depth clip runs before the history read, so its load doesn't keep the 2x history texels live
   float depth_clip = 1.0;
#if TAA_PREVIOUS_DEPTH_CLIP
   // The previous frame's farthest 3x3 depth at the reprojected pixel, 0 without a state
   const float previous_farthest_depth = asfloat(previous_lock_word & TAA_DEPTH_BITS);
   const float current_linear_depth = LinearizeDepth(closest_depth);
   const float depth_separation = current_linear_depth - previous_farthest_depth;
   if (previous_farthest_depth > 0.0 && depth_separation > 0.0)
   {
      const float depth_tolerance = lerp(TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE, TAA_PREVIOUS_DEPTH_TOLERANCE, saturate(speed / TAA_PREVIOUS_DEPTH_STATIC_SPEED));
      depth_clip = pow(saturate(depth_tolerance * current_linear_depth / depth_separation), TAA_PREVIOUS_DEPTH_POWER);
   }
   const float farthest_linear_depth = LinearizeDepth(farthest_depth);
   const bool depth_edge = current_linear_depth < farthest_linear_depth * (1.0 - TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE);
   const bool moving_edge = TAA_BORROWED_MOTION > 0.0 && (length(own_motion - motion) > TAA_BORROWED_MOTION || (depth_edge && speed > TAA_BORROWED_MOTION));
   if ((previous_lock_word & TAA_MOVING_EDGE_BIT) && (Flags & TAA_FLAG_MOVING_EDGE) && current_linear_depth >= previous_farthest_depth * (1.0 - TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE))
   {
      depth_clip = min(depth_clip, saturate(speed / TAA_BORROWED_STATIC_SPEED));
   }
#endif

#if TAA_UPSCALE
   const float4 history_sample = SampleHistory(state_history_position, InvOutputResolution);
#elif TAA_HISTORY_2X
   // The 4 history texels are 1 history texel apart, so they share their position past the taps and the bicubic weights:
   // each is an exact separable 4x4 bicubic of one 5x5 block of texels. "SampleHistory"'s 5 bilinear taps drop the 4
   // corner taps, an approximation that texels resampled every frame compound.
   int2 block_base;
   float2 block_fraction;
   BilinearFootprint((pixel + 0.25 + motion) * 2.0, block_base, block_fraction); // The top left texel's, in history texels
   const int2 block_origin = block_base - 1;
   float2 bicubic_weights[4];
   BicubicWeights(block_fraction, bicubic_weights[0], bicubic_weights[1], bicubic_weights[2], bicubic_weights[3]);
   const float dering = saturate(length(own_motion - motion) / TAA_HISTORY_2X_DERING_MOTION);
   // A block outside the tile (motion that differs within the group) is read from the texture
   const int2 tile_offset = block_origin - tile_origin;
   const bool in_tile = all(tile_offset >= 0) && all(tile_offset <= HISTORY_TILE - 5);
   float4 history_samples_2x[4];
   [unroll] for (uint block_texel = 0; block_texel < 4; block_texel++)
   {
      history_samples_2x[block_texel] = 0.0;
   }
   [unroll] for (int row = 0; row < 5; row++)
   {
      float4 row_texels[5];
      [unroll] for (int column = 0; column < 5; column++)
      {
         row_texels[column] = LoadHistory2x(in_tile, block_origin + int2(column, row), tile_origin, max_texel);
      }
      [unroll] for (uint row_texel = 0; row_texel < 4; row_texel++)
      {
         const int2 offset = int2(row_texel & 1, row_texel >> 1);
         const int tap = row - offset.y; // Of the texel's 4 rows
         if (tap < 0 || tap > 3)
         {
            continue;
         }
         float4 row_sum = 0.0;
         [unroll] for (int column_tap = 0; column_tap < 4; column_tap++)
         {
            row_sum += row_texels[offset.x + column_tap] * bicubic_weights[column_tap].x;
         }
         history_samples_2x[row_texel] += row_sum * bicubic_weights[tap].y;
      }
   }
   float3 history_mean = 0.0;
   [unroll] for (uint texel = 0; texel < 4; texel++)
   {
      // The deringing bounds are loaded again rather than tracked through the block, which kept 8 more vectors live there,
      // and only where there is deringing to do
      if (dering > 0.0)
      {
         const int2 nearest_origin = block_origin + 1 + int2(texel & 1, texel >> 1);
         float4 nearest_min = FLT_MAX;
         float4 nearest_max = -FLT_MAX;
         [unroll] for (uint nearest = 0; nearest < 4; nearest++)
         {
            const float4 nearest_texel = LoadHistory2x(in_tile, nearest_origin + int2(nearest & 1, nearest >> 1), tile_origin, max_texel);
            nearest_min = min(nearest_min, nearest_texel);
            nearest_max = max(nearest_max, nearest_texel);
         }
         history_samples_2x[texel] = lerp(history_samples_2x[texel], clamp(history_samples_2x[texel], nearest_min, nearest_max), dering);
      }
      // The negative lobes can take the weight below 0 next to texels without history
      history_samples_2x[texel].a = max(history_samples_2x[texel].a, 0.0);
      history_mean += history_samples_2x[texel].rgb * 0.25;
   }
#else
   float4 history_sample;
   [branch] if (TAA_QUALITY >= 1 && all(motion == floor(motion))) // Low takes one tap either way
   {
      history_sample = History.Load(int3(floor(history_position), 0)); // On a texel (a still pixel) the filter is that texel
   }
   else
   {
      history_sample = SampleHistory(history_position, InvRenderResolution);
   }
#endif

   // 3x3 neighborhood color box (the 3x3 and the cross, averaged into a "rounded" box)
   float3 current = 0.0;
   float3 min_3x3 = FLT_MAX;
   float3 max_3x3 = -FLT_MAX;
   float3 sum_3x3 = 0.0;
   float luminances[9];
   float3 min_cross = FLT_MAX;
   float3 max_cross = -FLT_MAX;
   float3 sum_cross = 0.0;
   float reactive = 0.0;
   float reactive_center = 0.0; // This pixel's own mask value (the 3x3 max is "reactive")
#if TAA_UPSCALE
   float3 neighborhood[9];
#endif
   [unroll] for (int y = -1; y <= 1; y++)
   {
      [unroll] for (int x = -1; x <= 1; x++)
      {
         const float4 tile_color = color_tile[color_tile_center + y * COLOR_TILE + x];
         const float3 color = tile_color.rgb;
         luminances[(y + 1) * 3 + (x + 1)] = tile_color.a;
         min_3x3 = min(min_3x3, color);
         max_3x3 = max(max_3x3, color);
         sum_3x3 += color;
         if (x == 0 || y == 0)
         {
            min_cross = min(min_cross, color);
            max_cross = max(max_cross, color);
            sum_cross += color;
         }
         if (x == 0 && y == 0)
         {
            current = color;
         }
#if TAA_UPSCALE
         neighborhood[(y + 1) * 3 + (x + 1)] = color;
#endif
      }
   }
#if TAA_REACTIVE
   [branch] if (Flags & TAA_FLAG_REACTIVE_MASK)
   {
      [unroll] for (int y = -1; y <= 1; y++)
      {
         [unroll] for (int x = -1; x <= 1; x++)
         {
            const float mask = ReactiveMask.Load(int3(clamp(pixel + int2(x, y), 0, max_pixel), 0));
            reactive = max(reactive, mask);
            if (x == 0 && y == 0)
            {
               reactive_center = mask;
            }
         }
      }
   }
#endif
   float3 box_min = 0.5 * (min_3x3 + min_cross);
   float3 box_max = 0.5 * (max_3x3 + max_cross);
   const float3 box_average = 0.5 * (sum_3x3 / 9.0 + sum_cross / 5.0);
   [branch] if (TAA_REACTIVE_BOX_SHRINK > 0.0 && reactive_center > 0.0)
   {
      box_min = lerp(box_min, current, saturate(reactive_center * TAA_REACTIVE_BOX_SHRINK));
      box_max = lerp(box_max, current, saturate(reactive_center * TAA_REACTIVE_BOX_SHRINK));
   }
   float max_history_weight = TAA_MAX_HISTORY_WEIGHT * (1.0 - min(reactive, TAA_REACTIVE_MAX));
   // Clipping into the current neighborhood also removes the bicubic's ringing.
   const float3 clip_target = clamp(box_average, box_min, box_max);

#if TAA_RESURRECT
#ifdef __spirv__
   const uint2 resurrection_index = uint2(pixel);
#else
   const uint resurrection_index = uint(pixel.y) * uint(RenderResolution.x) + uint(pixel.x);
#endif
   [branch] if (depth_clip < 1.0 && has_previous_state && speed < TAA_RESURRECT_MAX_SPEED && (Flags & TAA_FLAG_RESURRECTION))
   {
      const uint2 entry = Resurrection[resurrection_index];
      const float entry_depth = asfloat(entry.y & TAA_DEPTH_BITS);
      if (entry_depth > 0.0 && abs(current_linear_depth - entry_depth) <= TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE * current_linear_depth)
      {
         const float3 entry_color = float3(f16tof32(entry.x), f16tof32(entry.x >> 16), f16tof32(entry.y));
         // Trusted less the more the box clips it (see "TAA_RESURRECT_CLIP_TOLERANCE")
         const float3 entry_clipped = ClipToBox(entry_color, clip_target, box_min, box_max);
         const float clipped_share = dot(abs(entry_color - entry_clipped), 1.0) / max(dot(max(abs(entry_color), abs(entry_clipped)), 1.0), 1e-10);
         // The rejected share of the history is replaced by the entry
         const float restored = (1.0 - depth_clip) * saturate(1.0 - clipped_share / TAA_RESURRECT_CLIP_TOLERANCE);
         const float kept = depth_clip + restored;
         const float entry_share = restored / max(kept, 1e-6);
#if TAA_HISTORY_2X
         const float entry_samples = TAA_RESURRECT_FRAMES * TAA_HISTORY_2X_RATE;
         [unroll] for (uint restored_texel = 0; restored_texel < 4; restored_texel++)
         {
            history_samples_2x[restored_texel] = lerp(history_samples_2x[restored_texel], float4(entry_color, entry_samples / (entry_samples + 1.0)), entry_share);
         }
         history_mean = lerp(history_mean, entry_color, entry_share);
#else
         history_sample = lerp(history_sample, float4(entry_color, TAA_RESURRECT_FRAMES / (TAA_RESURRECT_FRAMES + 1.0)), entry_share);
#endif
         depth_clip = kept;
      }
   }
#endif

   float highlight_scale = 1.0;
#if TAA_HIGHLIGHT_LIMIT
   [branch] if (Flags & TAA_FLAG_HIGHLIGHT_LIMIT)
   {
      // Not under the reactive mask: sparks and lasers are thin highlights that hold little history
      highlight_scale = lerp(GetHighlightScale(color_tile_center), 1.0, saturate(reactive));
   }
#endif

   // The history's own box: a lock opens one side of it, a repeated sample both
   float3 history_box_min = box_min;
   float3 history_box_max = box_max;
#if TAA_HISTORY_2X
   const float3 history_color = history_mean;
#else
   const float3 history_color = history_sample.rgb;
#endif
   const float current_luminance = luminances[4];
#if TAA_LOCK
   const bool lock_static = speed < TAA_LOCK_MAX_SPEED && reactive <= 0.0;
   const uint previous_lock_frames = previous_lock_word & TAA_LOCK_FRAMES_MASK;
   float dissimilar_min = FLT_MAX;
   float dissimilar_max = -FLT_MAX;
   bool dark_feature = false;
   bool lock_hit = false;
   bool lock_candidate = false;
   [branch] if (lock_static || TAA_HISTORY_2X)
   {
      // A hit needs a neighbor TAA_LOCK_RATIO darker (bright feature) or brighter (dark feature) than the pixel. High
      // always takes this branch, as the min and max were up to 9% slower there behind "lock_static".
      const float min_luminance = min3(min3(luminances[0], luminances[1], luminances[2]), min3(luminances[3], luminances[5], luminances[6]), min(luminances[7], luminances[8]));
      const float max_luminance = max3(max3(luminances[0], luminances[1], luminances[2]), max3(luminances[3], luminances[5], luminances[6]), max(luminances[7], luminances[8]));
      lock_candidate = lock_static && (current_luminance > TAA_LOCK_RATIO * min_luminance || TAA_LOCK_RATIO * current_luminance < max_luminance);
   }
   [branch] if (lock_candidate)
   {
      uint similar = 1u << 4; // Bit n: neighbor n of the 3x3, in rows
      [unroll] for (uint neighbor_index = 0; neighbor_index < 9; neighbor_index++)
      {
         if (neighbor_index == 4)
         {
            continue;
         }
         const float neighbor_luminance = luminances[neighbor_index];
         if (max(neighbor_luminance, current_luminance) <= TAA_LOCK_SIMILAR * min(neighbor_luminance, current_luminance))
         {
            similar |= 1u << neighbor_index;
         }
         else
         {
            dissimilar_min = min(dissimilar_min, neighbor_luminance);
            dissimilar_max = max(dissimilar_max, neighbor_luminance);
         }
      }
      // The four 2x2 blocks that hold the center
      const bool wide = (similar & 0x1Bu) == 0x1Bu || (similar & 0x36u) == 0x36u || (similar & 0xD8u) == 0xD8u || (similar & 0x1B0u) == 0x1B0u;
      dark_feature = TAA_LOCK_RATIO * current_luminance < dissimilar_min;
      lock_hit = !wide && (dark_feature || current_luminance > TAA_LOCK_RATIO * dissimilar_max);
   }
   uint lock_state = 0; // The lock texture's low 16 bits; a hit's level is set once the pixel is resolved
   if (lock_hit)
   {
      lock_state = TAA_LOCK_FRAMES | (dark_feature ? TAA_LOCK_DARK_BIT : 0u);
   }
   else if (previous_lock_frames > 0)
   {
      lock_state = (previous_lock_word & (0xFFFFu & ~TAA_LOCK_FRAMES_MASK)) | (previous_lock_frames - 1);
      if (lock_static)
      {
         const float level_code = float(lock_state >> TAA_LOCK_LEVEL_SHIFT);
         // A level relative to the surround follows this frame's sample: it missed the feature, so it is the surround
         const float surround_ratio = exp2(level_code / 16.0);
         const float relative_level = ((lock_state & TAA_LOCK_DARK_BIT) ? (current_luminance / surround_ratio) : (current_luminance * surround_ratio));
         const float locked_luminance = ((lock_state & TAA_LOCK_ABSOLUTE_BIT) ? exp2((level_code - 512.0) / 16.0) : relative_level);
         // The history, scaled to the locked level where it is past it
         const float history_luminance = dot(history_color, Rec709_Luminance);
         const float level_scale = ((history_luminance > 1e-10) ? (locked_luminance / history_luminance) : 1.0);
         if (lock_state & TAA_LOCK_DARK_BIT)
         {
            history_box_min = min(box_min, history_color * max(level_scale, 1.0));
         }
         else
         {
            history_box_max = max(box_max, history_color * saturate(level_scale));
         }
      }
   }
#endif

#if TAA_REPEAT_CHECK
   const uint weights_index = (FrameIndex % TAA_JITTER_PHASES) % 3;
   const float3 sample_weights = ((weights_index == 0) ? float3(0.6, 0.2, 0.2) : ((weights_index == 1) ? float3(0.2, 0.6, 0.2) : float3(0.2, 0.2, 0.6)));
   const uint sample_code = f32tof16(clamp(dot(current, sample_weights), 1e-6, 60000.0)) >> 3;
   uint streak = 0;
   [branch] if (speed < TAA_REPEAT_MAX_SPEED && reactive <= 0.0 && has_previous_state && (Flags & TAA_FLAG_REPEAT_CHECK))
   {
      const float sample_value = f16tof32(sample_code << 3);
      const float period_value = f16tof32((PeriodSample.Load(int3(pixel, 0)) & TAA_SAMPLE_VALUE_MASK) << 3);
      if (period_value > 0.0 && abs(sample_value - period_value) <= TAA_REPEAT_TOLERANCE * max(sample_value, period_value))
      {
         streak = PreviousSample.Load(int3(pixel, 0)) >> TAA_SAMPLE_STREAK_SHIFT;
         streak = min(streak + ((streak < TAA_JITTER_PHASES || FrameIndex % TAA_JITTER_PHASES == 0) ? 1u : 0u), 15u);
      }
      if (streak >= TAA_JITTER_PHASES)
      {
         // The least it can be: the repeated period and the one it repeats. Past them the streak only counts period starts
         const float known_frames = max(2.0 * TAA_JITTER_PHASES, TAA_JITTER_PHASES * (float(streak) - TAA_JITTER_PHASES + 1.0) + 1.0);
         max_history_weight = min(TAA_REPEAT_MAX_HISTORY_WEIGHT, 1.0 - 1.0 / known_frames);
         if (depth_clip >= 1.0)
         {
            history_box_min = min(history_box_min, history_color);
            history_box_max = max(history_box_max, history_color);
         }
      }
   }
   OutputSample[pixel] = sample_code | (streak << TAA_SAMPLE_STREAK_SHIFT);
#endif

#if TAA_UPSCALE
   const float cap_fraction = min(ResamplingBlurCap(motion * render_scale, TAA_UPSCALE_BLUR_TOLERANCE), max_history_weight);
   const float sparse = TAA_UPSCALE_SPARSE * saturate((render_scale.x - TAA_UPSCALE_SPARSE_START) / (TAA_UPSCALE_SPARSE_FULL - TAA_UPSCALE_SPARSE_START));
   const float moving = saturate(length(motion * render_scale) / TAA_UPSCALE_STATIC_SPEED);
   const float sample_rate = render_scale.x * render_scale.y;
   const float cap_samples = cap_fraction / (1.0 - cap_fraction) / pow(abs(sample_rate), lerp(1.0, moving, sparse));
   const float3 history = ClipToBox(history_sample.rgb, clip_target, history_box_min, history_box_max);
   const float lanczos_scale = TAA_UPSCALE_LANCZOS_SCALE * max(2.0 / render_scale.x, 1.0);
   float3 lanczos_sum = 0.0;
   float lanczos_weight = 0.0;
   float3 current_sum = 0.0;
   float current_weight = 0.0;
   float3 gauss_sum = 0.0;
   float gauss_weight = 0.0;
   float gauss_max = 0.0;
   [unroll] for (int n = 0; n < 9; n++)
   {
      // This sample's offset from the output pixel's center, in output pixels
      const float2 offset = (pixel + float2(n % 3 - 1, n / 3 - 1) + 0.5 + Jitter - sample_center) * render_scale;
      const float box_weight = (all(abs(offset) < 0.5) ? 1.0 : 0.0);
      current_sum += neighborhood[n] * box_weight;
      current_weight += box_weight;
      const float pi_x = PI * max(length(offset) * lanczos_scale, 1e-4);
      const float lanczos = ((pi_x < 2.0 * PI) ? (sin(pi_x) * sin(0.5 * pi_x) / (0.5 * pi_x * pi_x)) : 0.0);
      lanczos_sum += neighborhood[n] * lanczos;
      lanczos_weight += lanczos;
      const float gauss = exp(-0.5 * dot(offset, offset) / (TAA_UPSCALE_SIGMA * TAA_UPSCALE_SIGMA));
      gauss_sum += neighborhood[n] * gauss;
      gauss_weight += gauss;
      gauss_max = max(gauss_max, gauss);
   }
   const float3 fallback_output = gauss_sum / gauss_weight;
   const float fallback_weight = TAA_UPSCALE_FALLBACK_WEIGHT * gauss_max;
   const float3 box_output = ((current_weight > 0.0) ? (current_sum / current_weight) : fallback_output);
   const float box_sample_weight = ((current_weight > 0.0) ? min(current_weight, 1.0) : fallback_weight);
   const bool has_lanczos = lanczos_weight > 1e-3;
   const float3 lanczos_output = (has_lanczos ? clamp(lanczos_sum / lanczos_weight, box_min, box_max) : fallback_output);
   const float lanczos_sample_weight = (has_lanczos ? (lanczos_weight * lanczos_scale * lanczos_scale / 0.7395) : fallback_weight);
   const float3 current_output = lerp(box_output, lanczos_output, sparse);
   const float sample_weight = lerp(box_sample_weight, lanczos_sample_weight, sparse);
   const float history_samples = min(history_sample.a / max(1.0 - history_sample.a, 1e-4), cap_samples);
   const float history_validity = (has_previous_state ? depth_clip : 0.0);
   const float history_weight_output = history_samples * history_validity;
   // Rejected history (depth clip, offscreen) is replaced even in pixels that got no sample this frame
   const float blend = ((history_samples > 0.0) ? (history_samples / (history_samples + sample_weight)) : 0.0) * history_validity;
   const float3 resolved = ToHalfRange(lerp(current_output, history, blend));
   const float accumulated = history_weight_output + sample_weight;
   OutputHistory[output_pixel] = float4(resolved, accumulated / (accumulated + 1.0));
   OutputColor[output_pixel] = float4(resolved, 1.0);
   const bool any_history = history_weight_output > 0.0;
#elif TAA_HISTORY_2X
   const float cap_fraction = min(ResamplingBlurCap(motion * 2.0, TAA_HISTORY_2X_BLUR_TOLERANCE), max_history_weight);
   const float cap_samples = cap_fraction / (1.0 - cap_fraction) * TAA_HISTORY_2X_RATE;
   const float3 clipped_mean = ClipToBox(history_mean, clip_target, history_box_min, history_box_max);
   const float3 mean_delta = history_mean - clip_target;
   const float mean_clip_ratio = saturate(length(clipped_mean - clip_target) / max(length(mean_delta), 1e-8));
   const float mean_clip_scale = ((dot(abs(mean_delta), 1.0) > 1e-8) ? mean_clip_ratio : 1.0);
   // Read again from the tile rather than kept in registers through the history block
   float3 neighborhood[9];
   [unroll] for (int neighbor = 0; neighbor < 9; neighbor++)
   {
      neighborhood[neighbor] = color_tile[color_tile_center + (neighbor / 3 - 1) * COLOR_TILE + (neighbor % 3 - 1)].rgb;
   }
   // Only the pixel's own sample can land in its texels. Their Gaussian still takes the neighbors undimmed
   neighborhood[4] *= highlight_scale;
   // The masked pixel's Gaussian around its center (see "TAA_HISTORY_2X")
   float3 pixel_gauss = 0.0;
   [branch] if (reactive_center > 0.0)
   {
      float pixel_gauss_peak;
      pixel_gauss = NeighborhoodGaussian(neighborhood, pixel, pixel + 0.5, pixel_gauss_peak);
   }
   float3 output_sum = 0.0;
   bool any_history = false;
   float history_frames = 0.0; // A texel gets "TAA_HISTORY_2X_RATE" samples per frame
   float4 resolved_texels[4]; // Stored after the loop, past their guard
   [unroll] for (uint sub = 0; sub < 4; sub++)
   {
      const int2 sub_offset = int2(sub & 1, sub >> 1);
      const float2 center = pixel + 0.25 + 0.5 * sub_offset; // Render pixels
      const float2 history_center = center + motion;
      const bool offscreen_2x = any(history_center < 0.0) || any(history_center >= RenderResolution);
      const float4 history_sample_2x = history_samples_2x[sub];
      const float3 history_2x = clipped_mean + (history_sample_2x.rgb - history_mean) * mean_clip_scale;
      float3 current_sum = 0.0;
      float current_weight = 0.0;
      [unroll] for (int n = 0; n < 9; n++)
      {
         const float2 offset = pixel + float2(n % 3 - 1, n / 3 - 1) + 0.5 + Jitter - center;
         const float box_weight = (all(abs(offset) < 0.25) ? 1.0 : 0.0);
         current_sum += neighborhood[n] * box_weight;
         current_weight += box_weight;
      }
      float gauss_max;
      const float3 gauss_estimate = NeighborhoodGaussian(neighborhood, pixel, center, gauss_max);
      const float3 texel_estimate = ((current_weight > 0.0) ? (current_sum / current_weight) : gauss_estimate);
      const float3 current_2x = lerp(texel_estimate, pixel_gauss, reactive_center);
      const float reactive_fallback_weight = reactive * TAA_HISTORY_2X_REACTIVE_FALLBACK * gauss_max;
      float sample_weight = ((current_weight > 0.0) ? min(current_weight, 1.0) : reactive_fallback_weight);
      if (TAA_HISTORY_2X_REACTIVE_SAMPLE)
      {
         sample_weight = max(sample_weight, reactive_center);
      }
      const float history_samples = min(history_sample_2x.a / max(1.0 - history_sample_2x.a, 1e-4), cap_samples);
      const float history_validity = ((offscreen_2x || (Flags & TAA_FLAG_RESET)) ? 0.0 : depth_clip);
      const float history_weight_2x = history_samples * history_validity;
      if (TAA_HISTORY_2X_DEFERRED > 0.0 && current_weight <= 0.0)
      {
         sample_weight = max(sample_weight, TAA_HISTORY_2X_DEFERRED * gauss_max * saturate(1.0 - history_weight_2x / TAA_HISTORY_2X_DEFERRED_SAMPLES));
      }
      // Rejected history (depth clip, offscreen) is replaced even in texels that got no sample this frame
      const float blend = ((history_samples > 0.0) ? (history_samples / (history_samples + sample_weight)) : 0.0) * history_validity;
      const float3 resolved_2x = lerp(current_2x, history_2x, blend);
      const float accumulated = history_weight_2x + sample_weight;
      resolved_texels[sub] = float4(resolved_2x, accumulated / (accumulated + 1.0));
      any_history = any_history || (history_weight_2x > 0.0);
      history_frames += history_weight_2x * (0.25 / TAA_HISTORY_2X_RATE);
   }
   // The guard of the 4 texels behind one branch on their half range test: faster than its select per channel
   [branch] if (!(all(abs(resolved_texels[0].rgb) <= FLT16_MAX) && all(abs(resolved_texels[1].rgb) <= FLT16_MAX) && all(abs(resolved_texels[2].rgb) <= FLT16_MAX) && all(abs(resolved_texels[3].rgb) <= FLT16_MAX)))
   {
      [unroll] for (uint fix = 0; fix < 4; fix++)
      {
         // Per channel: the color version's own branch in here costs ~1%
         resolved_texels[fix].rgb = float3(ToHalfRange(resolved_texels[fix].r), ToHalfRange(resolved_texels[fix].g), ToHalfRange(resolved_texels[fix].b));
      }
   }
   [unroll] for (uint store = 0; store < 4; store++)
   {
      OutputHistory[pixel * 2 + int2(store & 1, store >> 1)] = resolved_texels[store];
      output_sum += resolved_texels[store].rgb;
   }
   const float3 resolved = output_sum * 0.25;
   OutputColor[pixel] = float4(resolved, 1.0);
#else
   const float3 history = ClipToBox(history_sample.rgb, clip_target, history_box_min, history_box_max);
   const float history_weight_cap = min(ResamplingBlurCap(motion, TAA_RESAMPLING_BLUR_TOLERANCE), max_history_weight);
   const float history_weight = (has_previous_state ? (min(history_sample.a, history_weight_cap) * depth_clip) : 0.0);
   const float accumulated_weight = rcp(2.0 - history_weight);

   const float3 resolved = ToHalfRange(lerp(current * highlight_scale, history, history_weight));

   OutputHistory[pixel] = float4(resolved, accumulated_weight);
   // Written separately so the output can be the game's own texture (any format), while the history stays RGBA16F.
   OutputColor[pixel] = float4(resolved, 1.0);
   const bool any_history = history_weight > 0.0;
   const float history_frames = history_weight / max(1.0 - history_weight, 1e-4);
#endif

   uint lock_code = 0;
#if TAA_LOCK
   // A moving pixel holds no lock
   if (speed < TAA_LOCK_MAX_SPEED && any_history)
   {
      lock_code = lock_state;
      [branch] if (lock_hit)
      {
         // Rounded away from the surround: a level a step short would clip a little of the feature every cycle
         const float resolved_luminance = max(dot(resolved, Rec709_Luminance), 1e-10);
         const float surround_ratio = (dark_feature ? (dissimilar_max / resolved_luminance) : (resolved_luminance / max(dissimilar_min, 1e-10)));
         const bool absolute = surround_ratio > TAA_LOCK_MAX_SURROUND_RATIO;
         const float level_code = (absolute ? (log2(resolved_luminance) * 16.0 + (dark_feature ? 512.0 : 513.0)) : (log2(max(surround_ratio, 1.0)) * 16.0 + 1.0));
         lock_code |= (absolute ? TAA_LOCK_ABSOLUTE_BIT : 0u) | (uint(clamp(int(level_code), 0, 1023)) << TAA_LOCK_LEVEL_SHIFT);
      }
   }
#endif
#if TAA_PREVIOUS_DEPTH_CLIP
   const uint lock_high_bits = (asuint(farthest_linear_depth) & TAA_DEPTH_BITS) | (moving_edge ? TAA_MOVING_EDGE_BIT : 0u);
#else
   const uint lock_high_bits = 0;
#endif
   OutputLock[state_pixel] = lock_code | lock_high_bits;

#if TAA_RESURRECT
   // By thread group: a turn spread over single pixels makes every group pay for the entry's load. Never for a thread
   // past the edge (High has them), as its index is another pixel's.
   const uint2 resurrection_tile = uint2(pixel) / TAA_GROUP_SIZE;
   const bool resurrection_turn = (resurrection_tile.x + resurrection_tile.y * 3u + FrameIndex) % TAA_RESURRECT_PERIOD == 0 && all(pixel < int2(RenderResolution));
   [branch] if (Flags & TAA_FLAG_RESET)
   {
      Resurrection[resurrection_index] = 0;
   }
   else if (resurrection_turn && speed < TAA_RESURRECT_MAX_SPEED)
   {
      [branch] if (history_frames >= TAA_RESURRECT_MIN_FRAMES && reactive <= 0.0)
      {
         Resurrection[resurrection_index] = uint2(f32tof16(resolved.r) | (f32tof16(resolved.g) << 16), f32tof16(resolved.b) | (asuint(current_linear_depth) & TAA_DEPTH_BITS));
      }
   }
   else if (resurrection_turn)
   {
      // In motion, an entry not hidden behind something nearer shows another place by now
      const float entry_depth = asfloat(Resurrection[resurrection_index].y & TAA_DEPTH_BITS);
      if (current_linear_depth >= entry_depth * (1.0 - TAA_PREVIOUS_DEPTH_STATIC_TOLERANCE))
      {
         Resurrection[resurrection_index] = 0;
      }
   }
#endif
}
