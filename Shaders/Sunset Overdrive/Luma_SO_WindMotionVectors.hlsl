// The wind's motion for the instanced G-buffer draws: Luma draws it after each one whose vertex shader sways (main.cpp
// "shader_hashes_WindVS", "shader_hashes_WindThinLineVS"), on the game's geometry, instances and bindings. The velocity job never
// selects these static instances (foliage), so without it their pixels carry the camera's motion only. The camera velocity pass adds
// this to the motion vectors where the depth still matches (see "LinearDepthCameraVelocity_0x524BC7C4.ps_5_0.hlsl").
//
// The vertex shader replicates the position path of the game's 43 "MultiModelMatInstancedDrawCallCB" vertex shaders that project with
// m_ObjToClipMat and sway (0x99B08154's disassembly; THIN_LINE for the 40 of them with the thin line widening). It runs it with the
// current wind (m_AnimProgess, g_Frame_AmbientAnimationWeights) and the previous one (the previous progress, ...Prev, as the engine's
// own object velocity VS 0xD7C436BA does), both through the current m_ObjToClipMat. The jitter is the same at both ends, so it
// cancels. m_Force changes slowly with the gusts and stays current at both ends, as in the engine's velocity VS.

#ifndef THIN_LINE
#define THIN_LINE 0
#endif

cbuffer MultiPerViewportCB : register(b0)
{
   float4 g_VP_Unused0[42];
   float4 g_Frame_AmbientAnimationWeightsPrev;
   float4 g_Frame_AmbientAnimationWeights;
   float4 g_VP_Unused1;
   float3 g_VP_Unused2;
   float g_VP_ThinLinePixelScale;
}

// "PerModelMatInstancedDrawCall g_ModelMat_Instances[]", 17 rows per instance (up to the 64 KiB cbuffer limit)
cbuffer MultiModelMatInstancedDrawCallCB : register(b1)
{
   float4 g_ModelMat_InstanceRows[4096];
}

Buffer<float4> g_MainVBView : register(t55);       // Per vertex colors ("m_PaintingIndex" > 0)
Buffer<float4> g_SkinVBNrmTanView : register(t56); // Skinned normals and tangents
Buffer<int4> g_SkinVBPosView : register(t57);      // Skinned positions

static const uint INSTANCE_ROWS = 17;
static const uint ROW_FORCE = 12;      // xyz: m_Force
static const uint ROW_ANIM = 14;       // m_VertexScale, m_AnimProgess, m_AnimScale, m_TransformScale
static const uint ROW_FLAGS = 15;      // z: m_RenderFlags
static const uint ROW_PAINT_SKIN = 16; // x: m_PaintingIndex, y: m_SkinningIndex
static const uint RENDER_FLAG_SKINNED = 512;
static const uint RENDER_FLAG_THIN_LINE = 2048;

// The game's ambient animation noise, 61 entries plus 3 wrapped
static const float3 g_AmbientAnimationNoise[64] = {
    float3(0.840795994, 0.813890994, 0.312036008),
    float3(0.892849982, 0.503802001, 0.809280992),
    float3(0.311327994, 0.108149998, 0.746690989),
    float3(0.306975007, 0.958721995, 0.451885015),
    float3(0.399971992, 0.0812899992, 0.245684996),
    float3(0.0911770016, 0.787678003, 0.489735007),
    float3(0.429327011, 0.479088008, 0.994538009),
    float3(0.423417985, 0.977108002, 0.62846601),
    float3(0.191881999, 0.228920996, 0.785620987),
    float3(0.879886985, 0.622278988, 0.801218987),
    float3(0.840795994, 0.813890994, 0.312036008),
    float3(0.602730989, 0.0128049999, 0.545679986),
    float3(0.258922994, 0.129448995, 0.733609021),
    float3(0.30845499, 0.294580996, 0.913658023),
    float3(0.375182986, 0.978852987, 0.428443015),
    float3(0.414992005, 0.0156549998, 0.590460002),
    float3(0.995043993, 0.506597996, 0.56991601),
    float3(0.526623011, 0.186813995, 0.888852),
    float3(0.429767013, 0.974933982, 0.639661014),
    float3(0.66961199, 0.764757991, 0.111239001),
    float3(0.435360014, 0.183350995, 0.118483),
    float3(0.196026996, 0.505870998, 0.896946013),
    float3(0.182653993, 0.489446014, 0.113761999),
    float3(0.489892006, 0.974143982, 0.658383012),
    float3(0.975564003, 0.380409986, 0.597661972),
    float3(0.0441309996, 0.31892699, 0.403062999),
    float3(0.0250070002, 0.491436988, 0.344087988),
    float3(0.832404017, 0.177144006, 0.687807977),
    float3(0.908833981, 0.254218012, 0.350178003),
    float3(0.300319999, 0.904002011, 0.716587007),
    float3(0.242521003, 0.411377996, 0.0806540027),
    float3(0.924259007, 0.488238007, 0.764321983),
    float3(0.342563003, 0.971970975, 0.549565971),
    float3(0.31556201, 0.963127017, 0.461315989),
    float3(0.191885993, 0.889295995, 0.440721989),
    float3(0.469036013, 0.0293320008, 0.665868998),
    float3(0.741021991, 0.652844012, 0.910544991),
    float3(0.266223997, 0.79013598, 0.833420992),
    float3(0.908181012, 0.284287989, 0.691980004),
    float3(0.417762995, 0.790481985, 0.101430997),
    float3(0.150757, 0.62924999, 0.166347995),
    float3(0.0395059995, 0.353832006, 0.371235013),
    float3(0.0973910019, 0.254725009, 0.666571975),
    float3(0.77323699, 0.323679, 0.120194003),
    float3(0.285993993, 0.857065022, 0.223041996),
    float3(0.272433013, 0.0720840022, 0.377112001),
    float3(0.533814013, 0.314516991, 0.963091016),
    float3(0.153011993, 0.361124009, 0.167866006),
    float3(0.983538985, 0.469406992, 0.623504996),
    float3(0.477317005, 0.52839601, 0.00132299995),
    float3(0.0666199997, 0.506130993, 0.749287009),
    float3(0.848484993, 0.249520004, 0.243450001),
    float3(0.0369499996, 0.68530798, 0.464709014),
    float3(0.380286992, 0.014672, 0.511236012),
    float3(0.668457985, 0.0531239994, 0.351933002),
    float3(0.672277987, 0.0311360005, 0.522068977),
    float3(0.842112005, 0.351749003, 0.833137989),
    float3(0.233484998, 0.0770540014, 0.490698993),
    float3(0.641835988, 0.961169004, 0.368827999),
    float3(0.582642972, 0.627093017, 0.0235370006),
    float3(0.66039902, 0.630621016, 0.0447960012),
    float3(0.840795994, 0.813890994, 0.312036008),
    float3(0.892849982, 0.503802001, 0.809280992),
    float3(0.311327994, 0.108149998, 0.746690989),
};

float4 ObjectToClip(uint row, float3 position)
{
   return position.x * g_ModelMat_InstanceRows[row + 0] + position.y * g_ModelMat_InstanceRows[row + 1] + position.z * g_ModelMat_InstanceRows[row + 2] + g_ModelMat_InstanceRows[row + 3];
}

// The game's swayed position for one wind state. "sway_weights" is the vertex color squared, w (phase) first.
float4 SwayedClipPosition(uint row, float3 position, float4 sway_weights, float width, float3 normal, float anim_progress, float4 animation_weights)
{
   const float4 anim = g_ModelMat_InstanceRows[row + ROW_ANIM];
   const float phase = frac((sway_weights.x * 32.0 + anim_progress) * (1.0 / 61.0));
   const uint4 indices = uint4(phase * 61.0 + float4(0.0, 1.0, 2.0, 3.0));
   float3 noise = animation_weights.y * g_AmbientAnimationNoise[indices.y];
   noise = g_AmbientAnimationNoise[indices.x] * animation_weights.x + noise;
   noise = g_AmbientAnimationNoise[indices.z] * animation_weights.z + noise;
   noise = g_AmbientAnimationNoise[indices.w] * animation_weights.w + noise;
   position += (noise * anim.z + g_ModelMat_InstanceRows[row + ROW_FORCE].xyz) * sway_weights.yzw;
#if THIN_LINE
   // Lines thinner than a pixel widen along their normal to "g_VP_ThinLinePixelScale" pixels at their distance
   if ((asuint(g_ModelMat_InstanceRows[row + ROW_FLAGS].z) & RENDER_FLAG_THIN_LINE) != 0)
   {
      const float pixel_width = ObjectToClip(row, position).w * g_VP_ThinLinePixelScale;
      position += normal * max(pixel_width - width * anim.w, 0.0);
   }
#endif
   return ObjectToClip(row, position);
}

// The input signature is the 43 game shaders' own (one for all of them), register for register, as their input layout links to it
void main_vs(int4 position : POSITION0, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float3 normal : NORMAL0, float3 tangent : TANGENT0, float4 color : COLOR0, uint vertex_id : SV_VertexID, uint instance_id : SV_InstanceID, out float4 o_position : SV_Position, out float3 o_current_clip : TEXCOORD0, out float3 o_previous_clip : TEXCOORD1)
{
   const uint row = instance_id * INSTANCE_ROWS;
   const float4 anim = g_ModelMat_InstanceRows[row + ROW_ANIM];
   o_current_clip = 0.0;
   o_previous_clip = 0.0;
   // Instances without wind don't move: outside the clip volume, so only their vertices cost
   if (anim.z == 0.0)
   {
      o_position = float4(0.0, 0.0, 0.0, -1.0);
      return;
   }
   const uint render_flags = asuint(g_ModelMat_InstanceRows[row + ROW_FLAGS].z);
   const int2 paint_skin = asint(g_ModelMat_InstanceRows[row + ROW_PAINT_SKIN].xy);
   int4 object_position = position;
   if ((render_flags & RENDER_FLAG_SKINNED) != 0)
   {
      const uint skin_index = vertex_id + uint(paint_skin.y);
      object_position = g_SkinVBPosView.Load(skin_index * 2);
      normal = g_SkinVBNrmTanView.Load((skin_index << 2) | 2).xyz;
   }
   if (paint_skin.x > 0)
   {
      color = g_MainVBView.Load(vertex_id + uint(paint_skin.x));
   }
   const float4 scaled_position = float4(object_position) * float4(anim.xxx, 1.0);
   const float4 sway_weights = color.wxyz * color.wxyz;
   const float width = abs(scaled_position.w) * 0.0625 * anim.x;
   normal = normal * 2.0 - 1.0;

   const float4 current_clip = SwayedClipPosition(row, scaled_position.xyz, sway_weights, width, normal, anim.y, g_Frame_AmbientAnimationWeights);
   // Sunset.exe: m_AnimProgess = floor(T) + a per instance offset, the weights are a cubic of frac(T) (z + w = frac(T)), T advances
   // less than 1 per frame and wraps at 61 (the noise period). So the previous progress is one less when frac(T) wrapped.
   const float time_frac = g_Frame_AmbientAnimationWeights.z + g_Frame_AmbientAnimationWeights.w;
   const float previous_time_frac = g_Frame_AmbientAnimationWeightsPrev.z + g_Frame_AmbientAnimationWeightsPrev.w;
   const float previous_anim_progress = anim.y - (time_frac < previous_time_frac ? 1.0 : 0.0);
   const float4 previous_clip = SwayedClipPosition(row, scaled_position.xyz, sway_weights, width, normal, previous_anim_progress, g_Frame_AmbientAnimationWeightsPrev);
   o_position = current_clip;
   o_current_clip = current_clip.xyw;
   o_previous_clip = previous_clip.xyw;
}

// x: the UV motion (previous minus current) as two halves, y: the view depth (|clip w|) as float bits, which the combine compares with
// the final depth. 0 (the clear) is no wind.
uint2 main_ps(float4 pixel_position : SV_Position, float3 current_clip : TEXCOORD0, float3 previous_clip : TEXCOORD1) : SV_Target0
{
   const float2 motion_uv = (previous_clip.xy / previous_clip.z - current_clip.xy / current_clip.z) * float2(0.5, -0.5);
   return uint2(f32tof16(motion_uv.x) | (f32tof16(motion_uv.y) << 16), asuint(abs(current_clip.z)));
}
