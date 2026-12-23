// Runs the motion vector module (Effects/MotionVectors) on WARP: a few frames of a small scene through its events and DrawScene, then
// the motion vectors, masks and jitter it drew against the positions computed here. Core's services are the stubs below, so no hook,
// window or GPU is needed. "Run.cmd" builds it for x64 and Win32 and runs every case. The exit code is the failure count.
//   MotionVectorsTest <case>: 0 view projection, 1 world view projection from streamed vertices, 2 view and projection,
//   3 translated world, 4 masks only (a game with its own motion vectors), 5 a camera at row 0, a skinning palette in a resource,
//   draws of other views and without vertex buffer, and the game's own mask choice

#include <cmath>
#include <cstdio>
#include <functional>
#include <map>

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/MotionVectors/MotionVectorCoverage.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"

using Microsoft::WRL::ComPtr;

// ---- Core's services ----

namespace {
std::map<uint32_t, std::shared_ptr<const Luma::Shaders::CompiledShader>> replacement_files;
std::map<uint32_t, std::shared_ptr<const Luma::Shaders::CompiledShader>> bytecode_patches;
uint64_t variant_generation = 1;
bool luma_enabled = true;
std::vector<Luma::ShaderStage> original_stages; // Variants::UseOriginal's calls
int failures = 0;

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   if (condition)
      return;
   std::printf("FAIL line %d: %s\n", line, text);
   failures++;
}
} // namespace

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   if (level >= Level::Warning)
      std::printf("log: %.*s\n", int(message.size()), message.data());
}

bool Settings::IsEnabled() { return luma_enabled; }

DeviceData::DeviceData(Device device, const Resolutions&) : device(device) {}

namespace Shaders {
std::shared_ptr<Store> GetStore(Device)
{
   // Never dereferenced here: only passed to GetCompiledShader
   static const auto store = std::shared_ptr<Store>(std::shared_ptr<int>(), reinterpret_cast<Store*>(&variant_generation));
   return store;
}

std::shared_ptr<const CompiledShader> Variants::GetCompiledShader(const Store&, uint32_t hash, Source source)
{
   const auto& variants = source == Source::File ? replacement_files : bytecode_patches;
   const auto it = variants.find(hash);
   return it != variants.end() ? it->second : nullptr;
}

uint64_t Variants::GetAnyGeneration() { return variant_generation; }

bool Variants::IsLoaded() { return true; }

void Variants::UseOriginal(ID3D11DeviceContext*, ShaderStage stage) { original_stages.push_back(stage); }

Database::Shader* Database::Find(uint32_t) { return nullptr; }
} // namespace Shaders

bool Resources::Database::D3D11::BindRequested(ID3D11DeviceContext*, ShaderStage, const Shaders::CompiledShader&, const CustomData&, bool) { return false; }

void Draw::RunOriginal(const Game::D3D11::Call& call)
{
   if (call.draw->function == Hooks::D3D11::Function::DrawIndexed)
      call.context->DrawIndexed(call.draw->vertex_or_index_count, call.draw->start_vertex_or_index, call.draw->base_vertex);
   else
      call.context->Draw(call.draw->vertex_or_index_count, call.draw->start_vertex_or_index);
}

void Draw::D3D11::Save(ID3D11DeviceContext*, StateStack&) {}

void Draw::D3D11::Restore(ID3D11DeviceContext*, const StateStack&) {}
} // namespace Luma

namespace {
namespace MV = Luma::Effects::MotionVectors;
using Luma::Math::float2;
using Luma::Math::float3;
using MV::D3D11::Matrix44D;

constexpr uint32_t SIZE = 64;
constexpr float DEPTH = 2.f; // Every object's: its motion is the same on all its pixels
constexpr std::pair<uint32_t, uint32_t> PREVIOUS_SLOTS[] = {{0, 5}};
constexpr MV::Patch::Layout LAYOUT = {.object_slot = 0, .previous_slots = PREVIOUS_SLOTS, .jitter_slot = 6, .current_position_register = 14, .previous_position_register = 15, .target_slot = 1};
constexpr uint32_t PREVIOUS_VERTICES_SLOT = 100;
constexpr uint32_t MASK_SLOT = 4; // Masks only

// ---- The game's math ----

struct Constants
{
   float padding[4];
   float world[12];
   float view_projection[16];
   float row_world_view_projection[16];
   float view[16];
   float projection[16];
   float world_view[16];
   float pre_view_translation[4];
   float padding2[12];
   float row_translated_view_projection[16];
   float row_translated_world[16];
};

static_assert(sizeof(Constants) == 36 * 16);

Matrix44D Translate(float3 offset)
{
   Matrix44D matrix;
   matrix.m[3] = offset.x;
   matrix.m[7] = offset.y;
   matrix.m[11] = offset.z;
   return matrix;
}

Matrix44D GetProjection()
{
   Matrix44D matrix;
   matrix.m = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, -0.1, 0.0, 0.0, 1.0, 0.0};
   return matrix;
}

template <size_t N>
void Store(float (&destination)[N], const Matrix44D& matrix)
{
   for (size_t i = 0; i < N; i++)
      destination[i] = float(matrix.m[i]);
}

Constants MakeConstants(float3 object, float3 camera)
{
   const Matrix44D world = Translate(object);
   const Matrix44D view = Translate({-camera.x, -camera.y, -camera.z});
   const Matrix44D projection = GetProjection();
   Constants constants = {};
   Store(constants.world, world);
   Store(constants.view_projection, projection * view);
   Store(constants.row_world_view_projection, (projection * view * world).GetTransposed());
   Store(constants.view, view);
   Store(constants.projection, projection);
   Store(constants.world_view, view * world);
   constants.pre_view_translation[0] = -camera.x;
   constants.pre_view_translation[1] = -camera.y;
   constants.pre_view_translation[2] = -camera.z;
   Store(constants.row_translated_view_projection, projection.GetTransposed());
   Store(constants.row_translated_world, (view * world).GetTransposed());
   return constants;
}

float2 Project(float3 position, float3 camera)
{
   const float w = position.z - camera.z;
   return {(position.x - camera.x) / w, (position.y - camera.y) / w};
}

float2 GetMotion(float3 previous_position, float3 previous_camera, float3 position, float3 camera)
{
   const float2 previous = Project(previous_position, previous_camera);
   const float2 current = Project(position, camera);
   return {(previous.x - current.x) * 0.5f, (previous.y - current.y) * -0.5f};
}

// ---- The game's device calls, with the events Core's hooks raise ----

// Core only raises the events the module took
template <typename Callback, typename... Arguments>
void Raise(Callback callback, Arguments&&... arguments)
{
   if (callback)
      callback(std::forward<Arguments>(arguments)...);
}

struct Test
{
   Luma::Game::Events events;
   Luma::Game::D3D11::Events d3d11_events;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   std::unique_ptr<Luma::DeviceData> device_data;
   MV::D3D11::State* state = nullptr;

   std::array<uint32_t, 6> hashes = {};
   uint32_t next_hash = 1;
   std::map<std::string, std::pair<uint32_t, ComPtr<ID3D11VertexShader>>> vertex_shaders;
   std::map<std::string, std::pair<uint32_t, ComPtr<ID3D11PixelShader>>> pixel_shaders;
   ComPtr<ID3D11ComputeShader> fill_shader;
   ComPtr<ID3D11VertexShader> game_vertex_shader;
   ComPtr<ID3D11PixelShader> game_pixel_shader;
   ComPtr<ID3D11Texture2D> color;
   ComPtr<ID3D11RenderTargetView> color_rtv;
   ComPtr<ID3D11DepthStencilView> depth;
   ComPtr<ID3D11DepthStencilView> shadow_depth;
   ComPtr<ID3D11Buffer> mapped_constants;
   ComPtr<ID3D11Buffer> updated_constants;
   ComPtr<ID3D11Buffer> vertices;
   ComPtr<ID3D11Buffer> dynamic_vertices;
   ComPtr<ID3D11Buffer> indices;
   ComPtr<ID3DBlob> vertex_code;
   ComPtr<ID3D11InputLayout> input_layout;
   ComPtr<ID3D11BlendState> alpha_blend;
   ComPtr<ID3D11BlendState> additive_blend;

   void Create(const MV::D3D11::Config& config);
   void CreateShaders();
   ComPtr<ID3D11BlendState> CreateBlend(D3D11_BLEND source, D3D11_BLEND destination);
   ComPtr<ID3D11DepthStencilView> CreateDepth();
   ComPtr<ID3D11InputLayout> CreateInputLayout(std::span<const D3D11_INPUT_ELEMENT_DESC> elements);

   void BindVertexShader(const std::string& name);
   void BindPixelShader(const std::string& name);
   void BindVertices(ID3D11Buffer* buffer);
   void BindBlend(ID3D11BlendState* blend);
   void BindTargets(ID3D11DepthStencilView* dsv);
   // Through a Map or an UpdateSubresource
   void UploadConstants(const Constants& constants, bool map);
   void UploadVertices(std::span<const float3> data);

   void BeginScene(float2 jitter);
   Luma::Game::DrawResult Draw(Luma::Hooks::D3D11::Function function, UINT count, UINT start);

   Luma::Game::DrawResult DrawQuad(UINT start = 0) { return Draw(Luma::Hooks::D3D11::Function::DrawIndexed, 6, start); }

   void Fill(float depth_value);

   std::array<float, 4> Read(ID3D11Texture2D* texture, int x, int y);
   // Where a world position is drawn: its projection and the jitter
   std::array<float, 4> ReadAt(ID3D11Texture2D* texture, float3 position, float3 camera, float offset_x = 0.f);
   bool HasMotion(float3 position, float3 camera, float2 motion);
};

ComPtr<ID3DBlob> Compile(const char* entry, const char* target)
{
   ComPtr<ID3DBlob> code;
   ComPtr<ID3DBlob> errors;
   const std::wstring path = SOURCE_DIR L"MotionVectorsTest.hlsl";
   D3DCompileFromFile(path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors)
      std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
   CHECK(code);
   if (!code)
      std::exit(1);
   return code;
}

std::span<const uint8_t> GetBytes(const ComPtr<ID3DBlob>& code) { return {static_cast<const uint8_t*>(code->GetBufferPointer()), code->GetBufferSize()}; }

void Test::CreateShaders()
{
   for (const char* const name : {"VP_VS", "WVP_VS", "V_P_VS", "WV_P_VS", "PVT_VS", "Skinned_VS", "Pulled_VS"})
   {
      const ComPtr<ID3DBlob> code = Compile(name, "vs_5_0");
      auto& [hash, shader] = vertex_shaders[name];
      hash = next_hash++;
      device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
      d3d11_events.on_create_shader(device.Get(), Luma::ShaderStage::Vertex, hash, GetBytes(code), shader.Get());
      if (!input_layout)
      {
         vertex_code = code;
         const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0};
         input_layout = CreateInputLayout({&element, 1});
      }
   }
   for (const char* const name : {"Opaque_PS", "Blended_PS", "Glow_PS"})
   {
      const ComPtr<ID3DBlob> code = Compile(name, "ps_5_0");
      auto& [hash, shader] = pixel_shaders[name];
      hash = next_hash++;
      device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
      d3d11_events.on_create_shader(device.Get(), Luma::ShaderStage::Pixel, hash, GetBytes(code), shader.Get());
   }
   const ComPtr<ID3DBlob> fill = Compile("Fill_CS", "cs_5_0");
   device->CreateComputeShader(fill->GetBufferPointer(), fill->GetBufferSize(), nullptr, &fill_shader);
}

ComPtr<ID3D11InputLayout> Test::CreateInputLayout(std::span<const D3D11_INPUT_ELEMENT_DESC> elements)
{
   ComPtr<ID3D11InputLayout> layout;
   CHECK(SUCCEEDED(device->CreateInputLayout(elements.data(), UINT(elements.size()), vertex_code->GetBufferPointer(), vertex_code->GetBufferSize(), &layout)));
   // Requested only with the previous vertices
   CHECK((d3d11_events.on_init_input_layout != nullptr) == (state->config->previous_vertices_slot != UINT32_MAX));
   CHECK((d3d11_events.on_input_layout_destroyed != nullptr) == (d3d11_events.on_init_input_layout != nullptr));
   if (d3d11_events.on_init_input_layout)
      d3d11_events.on_init_input_layout(device.Get(), elements, layout.Get());
   return layout;
}

ComPtr<ID3D11BlendState> Test::CreateBlend(D3D11_BLEND source, D3D11_BLEND destination)
{
   D3D11_BLEND_DESC1 desc = {};
   for (D3D11_RENDER_TARGET_BLEND_DESC1& target : desc.RenderTarget)
      target = {TRUE, FALSE, source, destination, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_LOGIC_OP_NOOP, D3D11_COLOR_WRITE_ENABLE_ALL};
   d3d11_events.on_create_blend_state(device.Get(), desc);
   ComPtr<ID3D11Device1> device1;
   device.As(&device1);
   ComPtr<ID3D11BlendState1> blend;
   CHECK(SUCCEEDED(device1->CreateBlendState1(&desc, &blend)));
   return blend;
}

ComPtr<ID3D11DepthStencilView> Test::CreateDepth()
{
   const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_D32_FLOAT, SIZE, SIZE, 1, 1, D3D11_BIND_DEPTH_STENCIL);
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11DepthStencilView> view;
   device->CreateTexture2D(&desc, nullptr, &texture);
   device->CreateDepthStencilView(texture.Get(), nullptr, &view);
   return view;
}

constexpr float HALF_SIZE = 0.3f;
constexpr std::array<float2, 6> CORNERS = {{{-HALF_SIZE, -HALF_SIZE}, {-HALF_SIZE, HALF_SIZE}, {HALF_SIZE, -HALF_SIZE}, {HALF_SIZE, -HALF_SIZE}, {-HALF_SIZE, HALF_SIZE}, {HALF_SIZE, HALF_SIZE}}};

std::vector<float3> MakeQuad(float2 center)
{
   std::vector<float3> quad;
   for (const float2 corner : CORNERS)
      quad.push_back({center.x + corner.x, center.y + corner.y, 0.f});
   return quad;
}

void Test::Create(const MV::D3D11::Config& config)
{
   CHECK(MV::D3D11::AddEvents(events, d3d11_events, config));
   constexpr D3D_FEATURE_LEVEL LEVEL = D3D_FEATURE_LEVEL_11_1;
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &LEVEL, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
   {
      std::printf("no WARP device\n");
      std::exit(1);
   }
   device_data = std::make_unique<Luma::DeviceData>(device.Get(), Luma::Resolutions{});
   events.on_init_device(*device_data);
   state = MV::D3D11::GetState(device.Get());
   CHECK(state && state == MV::D3D11::GetState(context.Get()));
   CreateShaders();
   const CD3D11_TEXTURE2D_DESC color_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, SIZE, SIZE, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   device->CreateTexture2D(&color_desc, nullptr, &color);
   device->CreateRenderTargetView(color.Get(), nullptr, &color_rtv);
   depth = CreateDepth();
   shadow_depth = CreateDepth();
   const CD3D11_BUFFER_DESC mapped_desc(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
   const CD3D11_BUFFER_DESC updated_desc(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER);
   const CD3D11_BUFFER_DESC dynamic_desc(4096, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
   device->CreateBuffer(&mapped_desc, nullptr, &mapped_constants);
   device->CreateBuffer(&updated_desc, nullptr, &updated_constants);
   device->CreateBuffer(&dynamic_desc, nullptr, &dynamic_vertices);
   const std::vector<float3> quad = MakeQuad({});
   const D3D11_SUBRESOURCE_DATA vertex_data = {quad.data()};
   const CD3D11_BUFFER_DESC vertex_desc(UINT(quad.size() * sizeof(float3)), D3D11_BIND_VERTEX_BUFFER);
   device->CreateBuffer(&vertex_desc, &vertex_data, &vertices);
   // The same quad twice: draws from the second place have another key
   constexpr std::array<uint16_t, 12> INDICES = {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5};
   const D3D11_SUBRESOURCE_DATA index_data = {INDICES.data()};
   const CD3D11_BUFFER_DESC index_desc(sizeof(INDICES), D3D11_BIND_INDEX_BUFFER);
   device->CreateBuffer(&index_desc, &index_data, &indices);
   alpha_blend = CreateBlend(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA);
   additive_blend = CreateBlend(D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE);

   const CD3D11_VIEWPORT viewport(0.f, 0.f, float(SIZE), float(SIZE));
   context->RSSetViewports(1, &viewport);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->IASetInputLayout(input_layout.Get());
   context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
   Raise(d3d11_events.on_bind_index_buffer, context.Get(), indices.Get(), DXGI_FORMAT_R16_UINT, 0);
   MV::D3D11::EndFrame(*state, true);
}

void Test::BindVertexShader(const std::string& name)
{
   const auto& [hash, shader] = vertex_shaders.at(name);
   hashes[size_t(Luma::ShaderStage::Vertex)] = hash;
   game_vertex_shader = shader;
   context->VSSetShader(shader.Get(), nullptr, 0);
}

void Test::BindPixelShader(const std::string& name)
{
   const auto& [hash, shader] = pixel_shaders.at(name);
   hashes[size_t(Luma::ShaderStage::Pixel)] = hash;
   game_pixel_shader = shader;
   context->PSSetShader(shader.Get(), nullptr, 0);
}

void Test::BindVertices(ID3D11Buffer* buffer)
{
   constexpr UINT STRIDE = sizeof(float3);
   constexpr UINT OFFSET = 0;
   context->IASetVertexBuffers(0, 1, &buffer, &STRIDE, &OFFSET);
   Raise(d3d11_events.on_bind_vertex_buffers, context.Get(), 0, 1, &buffer, &STRIDE, &OFFSET);
}

void Test::BindBlend(ID3D11BlendState* blend)
{
   context->OMSetBlendState(blend, nullptr, UINT_MAX);
   Raise(d3d11_events.on_bind_blend_state, context.Get(), blend, nullptr, UINT_MAX);
}

void Test::BindTargets(ID3D11DepthStencilView* dsv) { context->OMSetRenderTargets(1, color_rtv.GetAddressOf(), dsv); }

void Test::UploadConstants(const Constants& constants, bool map)
{
   ID3D11Buffer* buffer = map ? mapped_constants.Get() : updated_constants.Get();
   Raise(d3d11_events.on_bind_constant_buffers, context.Get(), Luma::ShaderStage::Vertex, 0, 1, &buffer, nullptr, nullptr);
   context->VSSetConstantBuffers(0, 1, &buffer);
   if (!map)
   {
      Raise(d3d11_events.on_update_subresource, context.Get(), buffer, 0, nullptr, &constants, 0, 0, 0);
      context->UpdateSubresource(buffer, 0, nullptr, &constants, 0, 0);
      return;
   }
   D3D11_MAPPED_SUBRESOURCE mapped;
   context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
   Raise(d3d11_events.on_map, context.Get(), buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, mapped);
   std::memcpy(mapped.pData, &constants, sizeof(constants));
   Raise(d3d11_events.on_unmap, context.Get(), buffer, 0);
   context->Unmap(buffer, 0);
}

void Test::UploadVertices(std::span<const float3> data)
{
   D3D11_MAPPED_SUBRESOURCE mapped;
   context->Map(dynamic_vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
   Raise(d3d11_events.on_map, context.Get(), dynamic_vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, mapped);
   std::memcpy(mapped.pData, data.data(), data.size_bytes());
   Raise(d3d11_events.on_unmap, context.Get(), dynamic_vertices.Get(), 0);
   context->Unmap(dynamic_vertices.Get(), 0);
}

void Test::BeginScene(float2 jitter)
{
   constexpr FLOAT BLACK[4] = {};
   context->ClearRenderTargetView(color_rtv.Get(), BLACK);
   context->ClearDepthStencilView(depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
   context->ClearDepthStencilView(shadow_depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
   BindTargets(depth.Get());
   BindBlend(nullptr);
   BindVertices(vertices.Get());
   BindPixelShader("Opaque_PS");
   CHECK(MV::D3D11::BeginFrame(*state, depth.Get(), {SIZE, SIZE}, jitter));
}

Luma::Game::DrawResult Test::Draw(Luma::Hooks::D3D11::Function function, UINT count, UINT start)
{
   const Luma::Game::D3D11::DrawCall draw = {.function = function, .vertex_or_index_count = count, .start_vertex_or_index = start};
   const Luma::Game::D3D11::Call call = {.device = device.Get(), .context = context.Get(), .device_data = device_data.get(), .draw = &draw, .hashes = hashes};
   const Luma::Game::DrawResult result = state->config->masks_only ? MV::D3D11::DrawMasks(*state, call) : MV::D3D11::DrawScene(*state, call);
   if (result == Luma::Game::DrawResult::None)
      Luma::Draw::RunOriginal(call);
   return result;
}

void Test::Fill(float depth_value)
{
   CHECK(state->fill_pending);
   CHECK(MV::D3D11::EnsureReactiveMasks(*state, state->scene_size, true));
   context->OMSetRenderTargets(0, nullptr, nullptr);
   float constants[20] = {};
   for (size_t i = 0; i < 16; i++)
      constants[i] = float(state->reprojection.m[i]);
   constants[16] = state->jitter_ndc.x;
   constants[17] = state->jitter_ndc.y;
   constants[18] = depth_value;
   ComPtr<ID3D11Buffer> buffer;
   const CD3D11_BUFFER_DESC desc(sizeof(constants), D3D11_BIND_CONSTANT_BUFFER);
   const D3D11_SUBRESOURCE_DATA data = {constants};
   device->CreateBuffer(&desc, &data, &buffer);
   ID3D11UnorderedAccessView* const outputs[] = {state->uav.Get(), state->device_depth_uav.Get(), state->reactive_uav.Get(), state->transparency_uav.Get()};
   context->CSSetConstantBuffers(0, 1, buffer.GetAddressOf());
   context->CSSetShaderResources(0, 1, state->reactive_target_srv.GetAddressOf());
   context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
   context->CSSetShader(fill_shader.Get(), nullptr, 0);
   context->Dispatch(SIZE / 8, SIZE / 8, 1);
   constexpr ID3D11UnorderedAccessView* NONE[4] = {};
   ID3D11ShaderResourceView* const no_view = nullptr;
   context->CSSetUnorderedAccessViews(0, 4, NONE, nullptr);
   context->CSSetShaderResources(0, 1, &no_view);
   state->fill_pending = false;
}

std::array<float, 4> Test::Read(ID3D11Texture2D* texture, int x, int y)
{
   D3D11_TEXTURE2D_DESC desc;
   texture->GetDesc(&desc);
   desc.Usage = D3D11_USAGE_STAGING;
   desc.BindFlags = 0;
   desc.MiscFlags = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> staging;
   device->CreateTexture2D(&desc, nullptr, &staging);
   context->CopyResource(staging.Get(), texture);
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
      return {};
   const uint8_t* const row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
   std::array<float, 4> result = {};
   const auto read = [&]<typename T>(const T* texels, size_t components, auto convert) {
      for (size_t i = 0; i < components; i++)
         result[i] = convert(texels[size_t(x) * components + i]);
   };
   const auto from_unorm = [](uint8_t value) { return float(value) / 255.f; };
   switch (desc.Format)
   {
   case DXGI_FORMAT_R16G16B16A16_FLOAT: read(reinterpret_cast<const uint16_t*>(row), 4, DirectX::PackedVector::XMConvertHalfToFloat); break;
   case DXGI_FORMAT_R16G16_FLOAT: read(reinterpret_cast<const uint16_t*>(row), 2, DirectX::PackedVector::XMConvertHalfToFloat); break;
   case DXGI_FORMAT_R8G8_UNORM: read(row, 2, from_unorm); break;
   case DXGI_FORMAT_R8_UNORM: read(row, 1, from_unorm); break;
   default: CHECK(false); break;
   }
   context->Unmap(staging.Get(), 0);
   return result;
}

std::array<float, 4> Test::ReadAt(ID3D11Texture2D* texture, float3 position, float3 camera, float offset_x)
{
   const float2 clip = Project(position, camera);
   const float x = (clip.x * 0.5f + 0.5f) * float(SIZE) + state->jitter.x + offset_x;
   const float y = (clip.y * -0.5f + 0.5f) * float(SIZE) + state->jitter.y;
   return Read(texture, int(std::floor(x)), int(std::floor(y)));
}

bool Test::HasMotion(float3 position, float3 camera, float2 motion)
{
   // Up to half a pixel from the position, where a camera moving forward makes the motion differ by its scale (5%)
   constexpr float TOLERANCE = 0.5f / float(SIZE) * 0.05f + 5e-5f;
   const std::array<float, 4> read = ReadAt(state->texture.Get(), position, camera);
   const bool equal = std::abs(read[0] - motion.x) < TOLERANCE && std::abs(read[1] - motion.y) < TOLERANCE;
   if (!equal)
      std::printf("motion (%f, %f), expected (%f, %f)\n", read[0], read[1], motion.x, motion.y);
   return equal;
}

// ---- The cases ----

bool AcceptColor(const D3D11_RENDER_TARGET_VIEW_DESC&, const D3D11_TEXTURE2D_DESC& texture) { return texture.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && (texture.BindFlags & D3D11_BIND_SHADER_RESOURCE); }

bool Always(const Luma::DeviceData&) { return true; }

constexpr MV::Camera VP_CAMERAS[] = {{.row = 4}};
constexpr MV::Camera WVP_CAMERAS[] = {{.row = 4}, {.type = MV::CameraType::WorldViewProjection, .row = 8, .row_vectors = true}};
constexpr MV::Camera V_P_CAMERAS[] = {{.type = MV::CameraType::WorldViewAndProjection, .row = 20, .projection_row = 16, .rows_read = 3}, {.type = MV::CameraType::ViewAndProjection, .row = 12, .projection_row = 16, .rows_read = 3}};
constexpr MV::Camera PVT_CAMERAS[] = {{.row = 28, .row_vectors = true}};
constexpr MV::TieBreakRow WORLD_ROWS[] = {{.row = 1}};
constexpr MV::TieBreakRow WVP_ROWS[] = {{.row = 8, .row_vectors = true}, {.row = 1}};
constexpr MV::TieBreakRow PVT_ROWS[] = {{.row = 32, .row_vectors = true}};

constexpr MV::Camera SKINNED_CAMERAS[] = {{.row = 0, .row_vectors = true}};
constexpr MV::TieBreakRow SKINNED_ROWS[] = {{.row = 4, .row_vectors = true}};

bool IsNearlyFrameCamera(const std::vector<uint8_t>& constants, const MV::D3D11::PatchedVertexShader& shader, const std::vector<uint8_t>& frame_camera)
{
   std::array<float, 16> own;
   std::array<float, 16> frame;
   std::memcpy(own.data(), constants.data() + shader.camera_offset, sizeof(own));
   std::memcpy(frame.data(), frame_camera.data(), sizeof(frame));
   return std::ranges::equal(own, frame, [](float a, float b) { return std::abs(a - b) < 1e-4f; });
}

MV::PixelPatch GetTestMaskPatch(const D3D11_RENDER_TARGET_BLEND_DESC& blend, uint32_t pixel_shader_hash, bool writes_depth)
{
   CHECK(pixel_shader_hash != 0 && writes_depth);
   return blend.BlendEnable && blend.SrcBlend == D3D11_BLEND_INV_DEST_COLOR && blend.DestBlend == D3D11_BLEND_ONE ? MV::PixelPatch::MaskAdditiveOne : MV::PixelPatch::Count;
}

MV::D3D11::Config MakeConfig(int test_case)
{
   MV::D3D11::Config config = {.layout = LAYOUT, .accept_scene_color = AcceptColor, .reactive_mask_used = Always, .can_fill = Always, .mask_unmatched_blended = Always};
   switch (test_case)
   {
   case 0:
      config.cameras = VP_CAMERAS;
      config.frame_camera = VP_CAMERAS[0];
      config.tie_break_rows = WORLD_ROWS;
      config.previous_vertices_slot = PREVIOUS_VERTICES_SLOT;
      config.patches_replacement = [](uint32_t) { return true; };
      break;
   case 1:
      config.cameras = WVP_CAMERAS;
      config.frame_camera = WVP_CAMERAS[0];
      config.tie_break_rows = WVP_ROWS;
      config.previous_vertices_slot = PREVIOUS_VERTICES_SLOT;
      config.streamed_vertices = true;
      break;
   case 2:
      config.cameras = V_P_CAMERAS;
      config.frame_camera = V_P_CAMERAS[1];
      config.tie_break_rows = WORLD_ROWS;
      break;
   case 3:
      config.cameras = PVT_CAMERAS;
      config.frame_camera = PVT_CAMERAS[0];
      config.tie_break_rows = PVT_ROWS;
      config.pre_view_translation_row = 24;
      break;
   case 5:
      config.cameras = SKINNED_CAMERAS;
      config.frame_camera = SKINNED_CAMERAS[0];
      config.tie_break_rows = SKINNED_ROWS;
      config.frame_camera_only = true;
      config.jitter_without_vertex_buffer = true;
      config.previous_resources = true;
      config.palette_slot = 0;
      config.drawn_with_frame_camera = IsNearlyFrameCamera;
      config.get_mask_patch = GetTestMaskPatch;
      break;
   case 4: config = {.reactive_slot = MASK_SLOT, .masks_only = true}; break;
   default: break;
   }
   return config;
}

// The last frame is the one checked. A constant buffer is followed from its first draw, so the first frame misses uploads.
constexpr size_t FRAMES = 3;
constexpr float3 CAMERAS[2] = {{0.f, 0.f, 0.f}, {0.12f, -0.08f, 0.1f}};
constexpr float2 JITTERS[2] = {{0.25f, -0.375f}, {4.f, 3.f}};

// Objects told apart by their transform (one still, one moving), one that's new, blended draws and what isn't the scene's
void RunObjects(Test& test, const std::string& still_shader, const std::string& moving_shader)
{
   using Luma::Game::DrawResult;
   constexpr float3 STILL = {-1.f, 0.f, DEPTH};
   constexpr float3 MOVING[2] = {{1.f, 0.f, DEPTH}, {1.1f, 0.15f, DEPTH}};
   constexpr float3 BLENDED[2] = {{0.f, 1.f, DEPTH}, {0.1f, 1.f, DEPTH}};
   constexpr float3 NEW = {-1.f, -1.f, DEPTH};
   constexpr float3 ADDITIVE = {1.f, -1.f, DEPTH};
   constexpr float3 EMPTY = {0.f, 0.f, DEPTH};
   MV::D3D11::State& state = *test.state;
   for (size_t frame = 0; frame < FRAMES; frame++)
   {
      const bool last = frame == FRAMES - 1;
      const float3 camera = CAMERAS[last];
      test.BeginScene(JITTERS[last]);
      // A depth only draw for another view: the game's shader, no motion vectors
      test.BindVertexShader(still_shader);
      test.BindTargets(test.shadow_depth.Get());
      test.UploadConstants(MakeConstants(EMPTY, camera), true);
      CHECK(test.DrawQuad() == DrawResult::None);
      ComPtr<ID3D11VertexShader> bound;
      test.context->VSGetShader(&bound, nullptr, nullptr);
      CHECK(bound == test.game_vertex_shader);
      constexpr FLOAT BLACK[4] = {};
      test.context->ClearRenderTargetView(test.color_rtv.Get(), BLACK);
      test.BindTargets(test.depth.Get());

      test.UploadConstants(MakeConstants(STILL, camera), true);
      CHECK(test.DrawQuad() == DrawResult::Replaced);
      test.BindVertexShader(moving_shader);
      test.UploadConstants(MakeConstants(MOVING[last], camera), false);
      CHECK(test.DrawQuad() == DrawResult::Replaced);
      if (last)
      {
         test.UploadConstants(MakeConstants(NEW, camera), true);
         CHECK(test.DrawQuad(6) == DrawResult::Replaced);
      }
      test.BindPixelShader("Blended_PS");
      test.BindBlend(test.alpha_blend.Get());
      test.UploadConstants(MakeConstants(BLENDED[last], camera), true);
      CHECK(test.DrawQuad() == DrawResult::Replaced);
      test.BindBlend(test.additive_blend.Get());
      test.UploadConstants(MakeConstants(ADDITIVE, camera), true);
      CHECK(test.DrawQuad() == DrawResult::None);
      // The next opaque draw doesn't write the mask
      test.BindPixelShader("Opaque_PS");
      test.BindBlend(nullptr);
      CHECK(test.DrawQuad() == DrawResult::Replaced);

      ID3D11Texture2D* const color = test.color.Get();
      ID3D11Texture2D* const mask = state.reactive_target.Get();
      CHECK(test.ReadAt(color, STILL, camera)[0] == 0.25f);
      CHECK(test.ReadAt(color, STILL, camera, 4.f)[0] == 0.25f && test.ReadAt(color, STILL, camera, -4.f)[0] == 0.25f);
      CHECK(test.ReadAt(color, STILL, camera, 6.f)[0] == 0.f && test.ReadAt(color, STILL, camera, -6.f)[0] == 0.f);
      CHECK(test.ReadAt(state.texture.Get(), EMPTY, camera)[0] == 65504.f);
      CHECK(test.ReadAt(mask, STILL, camera)[0] == 0.f);
      CHECK(test.ReadAt(mask, ADDITIVE, camera)[0] > 0.1f && test.ReadAt(mask, ADDITIVE, camera)[1] == 0.f);
      // Masked while its own motion is unknown
      CHECK(std::abs(test.ReadAt(mask, BLENDED[last], camera)[0] - (frame == 0 ? 0.75f : 0.f)) < 0.01f);
      if (last)
      {
         const float3 previous_camera = CAMERAS[0];
         CHECK(test.HasMotion(STILL, camera, GetMotion(STILL, previous_camera, STILL, camera)));
         CHECK(test.HasMotion(MOVING[1], camera, GetMotion(MOVING[0], previous_camera, MOVING[1], camera)));
         CHECK(test.HasMotion(BLENDED[1], camera, GetMotion(BLENDED[0], previous_camera, BLENDED[1], camera)));
         CHECK(test.HasMotion(NEW, camera, GetMotion(NEW, previous_camera, NEW, camera)));
         // No draw there: the camera's motion at the fill's depth
         const float distance = DEPTH - camera.z;
         test.Fill((distance - 0.1f) / distance);
         CHECK(test.HasMotion(EMPTY, camera, GetMotion(EMPTY, previous_camera, EMPTY, camera)));
         CHECK(test.HasMotion(MOVING[1], camera, GetMotion(MOVING[0], previous_camera, MOVING[1], camera)));
         CHECK(test.ReadAt(state.reactive.Get(), ADDITIVE, camera)[0] > 0.1f);
      }
      MV::D3D11::EndFrame(state, true);
   }
   // Whatever matrices its shader reads, the object is kept in world space, where it holds still while the camera moves
   const bool row_vectors = !state.config->tie_break_rows.empty() && state.config->tie_break_rows[0].row_vectors;
   bool in_world_space = false;
   for (const auto& [key, objects] : state.objects.Current())
   {
      for (const MV::D3D11::SceneObject& object : objects)
      {
         const float3 translation = row_vectors ? float3{object.transform[9], object.transform[10], object.transform[11]} : float3{object.transform[3], object.transform[7], object.transform[11]};
         in_world_space |= std::abs(translation.x - STILL.x) < 1e-4f && std::abs(translation.y - STILL.y) < 1e-4f && std::abs(translation.z - STILL.z) < 1e-4f;
      }
   }
   CHECK(in_world_space);
   CHECK(state.last_stats.matched == 4 && state.last_stats.camera_only == 1 && state.last_stats.uncopied == 0);
   CHECK(state.last_stats.maps != 0 && state.last_stats.updates != 0 && state.last_stats.jitter_draws == 1);
}

// A vertex buffer the CPU rewrites with the same constants: the motion is the vertices'
void RunCpuVertices(Test& test)
{
   constexpr float3 OBJECT = {0.f, 0.f, DEPTH};
   float2 center = {};
   for (int frame = 0; frame < 5; frame++)
   {
      const float2 previous = center;
      center = {float(frame) * 0.1f, float(frame) * -0.05f};
      test.BeginScene({});
      test.BindVertexShader("VP_VS");
      test.UploadVertices(MakeQuad(center));
      test.BindVertices(test.dynamic_vertices.Get());
      test.UploadConstants(MakeConstants(OBJECT, {}), true);
      test.DrawQuad();
      if (frame == 4)
      {
         const float3 position = {center.x, center.y, DEPTH};
         CHECK(test.HasMotion(position, {}, GetMotion({previous.x, previous.y, DEPTH}, {}, position, {})));
         CHECK(test.state->stats.previous_vertices == 1);
      }
      MV::D3D11::EndFrame(*test.state, true);
   }
}

// Which layouts have a known POSITION, and that a destroyed one's is forgotten
void RunInputLayouts(Test& test)
{
   constexpr D3D11_INPUT_ELEMENT_DESC NORMAL = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
   const auto find = [&](std::initializer_list<D3D11_INPUT_ELEMENT_DESC> elements) {
      const ComPtr<ID3D11InputLayout> layout = test.CreateInputLayout(elements);
      const auto it = test.state->input_positions.find(layout.Get());
      const std::optional<MV::D3D11::InputPosition> position = it != test.state->input_positions.end() ? std::optional(it->second) : std::nullopt;
      test.d3d11_events.on_input_layout_destroyed(test.device.Get(), layout.Get());
      CHECK(!test.state->input_positions.contains(layout.Get()));
      return position;
   };
   const auto offset = find({NORMAL, {"position", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}});
   CHECK(offset && offset->slot == 0 && offset->offset == 12 && offset->components == 4);
   const auto other_slot = find({NORMAL, {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0}});
   CHECK(other_slot && other_slot->slot == 1 && other_slot->offset == 0 && other_slot->components == 3);
   CHECK(!find({NORMAL, {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0}}));
   CHECK(!find({{"POSITION", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}}));
}

// What the module binds of the game's context: all of it the game's again after a restore
struct Bindings
{
   ComPtr<ID3D11VertexShader> vertex_shader;
   ComPtr<ID3D11PixelShader> pixel_shader;
   std::array<ComPtr<ID3D11RenderTargetView>, 3> targets; // The scene color, the motion vectors and the mask
   ComPtr<ID3D11DepthStencilView> dsv;
   ComPtr<ID3D11Buffer> previous_constants;
   std::array<UINT, 2> previous_range = {};
   ComPtr<ID3D11Buffer> jitter;
   ComPtr<ID3D11ShaderResourceView> previous_vertices;

   explicit Bindings(const Test& test)
   {
      test.context->VSGetShader(&vertex_shader, nullptr, nullptr);
      test.context->PSGetShader(&pixel_shader, nullptr, nullptr);
      ID3D11RenderTargetView* views[3] = {};
      test.context->OMGetRenderTargets(3, views, &dsv);
      for (size_t i = 0; i < targets.size(); i++)
         targets[i].Attach(views[i]);
      ComPtr<ID3D11DeviceContext1> context1;
      test.context.As(&context1);
      context1->VSGetConstantBuffers1(LAYOUT.previous_slots[0].second, 1, &previous_constants, &previous_range[0], &previous_range[1]);
      test.context->VSGetConstantBuffers(LAYOUT.jitter_slot, 1, &jitter);
      test.context->VSGetShaderResources(PREVIOUS_VERTICES_SLOT, 1, &previous_vertices);
   }
};

// Luma turned off between two scene draws (`mid_scene`), or the upscaler alone with the present
void RunTurnedOff(Test& test, bool mid_scene)
{
   using Luma::Game::DrawResult;
   constexpr float3 OBJECT = {0.f, 0.f, DEPTH};
   constexpr float3 ADDITIVE = {1.f, -1.f, DEPTH};
   constexpr float2 JITTER = {4.f, 3.f};
   constexpr std::array<UINT, 2> RANGE = {16, 16};
   MV::D3D11::State& state = *test.state;
   // The game's own buffers at the module's slots, one of them with a range
   ID3D11Buffer* game_buffers[] = {test.updated_constants.Get(), test.updated_constants.Get()};
   std::array<UINT, 2> range = RANGE;
   ComPtr<ID3D11DeviceContext1> context1;
   test.context.As(&context1);
   test.d3d11_events.on_bind_constant_buffers(test.context.Get(), Luma::ShaderStage::Vertex, LAYOUT.previous_slots[0].second, 1, game_buffers, &range[0], &range[1]);
   context1->VSSetConstantBuffers1(LAYOUT.previous_slots[0].second, 1, game_buffers, &range[0], &range[1]);
   test.d3d11_events.on_bind_constant_buffers(test.context.Get(), Luma::ShaderStage::Vertex, LAYOUT.jitter_slot, 1, game_buffers, nullptr, nullptr);
   test.context->VSSetConstantBuffers(LAYOUT.jitter_slot, 1, game_buffers);

   float2 center = {};
   const auto draw_frame = [&](int frame) {
      const float2 previous = center;
      center = {float(frame) * 0.1f, float(frame) * -0.05f};
      test.BeginScene(JITTER);
      test.BindVertexShader("VP_VS");
      test.UploadVertices(MakeQuad(center));
      test.BindVertices(test.dynamic_vertices.Get());
      test.UploadConstants(MakeConstants(OBJECT, {}), true);
      CHECK(test.DrawQuad() == DrawResult::Replaced);
      return GetMotion({previous.x, previous.y, DEPTH}, {}, {center.x, center.y, DEPTH}, {});
   };
   for (int frame = 0; frame < 4; frame++)
   {
      draw_frame(frame);
      if (frame < 3)
         MV::D3D11::EndFrame(state, true);
   }
   Bindings bound(test);
   CHECK(bound.vertex_shader != test.game_vertex_shader && bound.pixel_shader != test.game_pixel_shader);
   CHECK(bound.targets[1] && bound.targets[1] == state.rtv);
   CHECK(bound.previous_constants != test.updated_constants);
   CHECK(bound.jitter == state.jitter_buffer);
   // The mask is bound by a blended draw only
   test.BindPixelShader("Blended_PS");
   test.BindBlend(test.additive_blend.Get());
   test.UploadConstants(MakeConstants(ADDITIVE, {}), true);
   CHECK(test.DrawQuad() == DrawResult::None);
   bound = Bindings(test);
   CHECK(bound.vertex_shader != test.game_vertex_shader && bound.pixel_shader != test.game_pixel_shader);
   CHECK(bound.targets[2] && bound.targets[2] == state.reactive_target_rtv);

   original_stages.clear();
   if (mid_scene)
   {
      luma_enabled = false;
      test.d3d11_events.on_draw_while_off(test.context.Get());
      CHECK(original_stages.size() == 2);
   }
   else
   {
      // Restored at the next frame's first upload
      MV::D3D11::EndFrame(state, false);
      test.UploadConstants(MakeConstants(OBJECT, {}), true);
      CHECK(original_stages.empty());
   }
   bound = Bindings(test);
   CHECK(bound.vertex_shader == test.game_vertex_shader && bound.pixel_shader == test.game_pixel_shader);
   CHECK(bound.targets[0] == test.color_rtv && !bound.targets[1] && !bound.targets[2] && bound.dsv == test.depth);
   CHECK(bound.previous_constants == test.updated_constants && bound.previous_range == RANGE);
   CHECK(bound.jitter == test.updated_constants);
   CHECK(!bound.previous_vertices);

   // The game's draws alone: no jitter
   constexpr FLOAT BLACK[4] = {};
   test.context->ClearRenderTargetView(test.color_rtv.Get(), BLACK);
   test.context->ClearDepthStencilView(test.depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
   test.BindBlend(nullptr);
   test.BindVertices(test.vertices.Get());
   test.UploadConstants(MakeConstants(OBJECT, {}), true);
   test.context->DrawIndexed(6, 0, 0);
   constexpr int MIDDLE = SIZE / 2;
   CHECK(test.Read(test.color.Get(), MIDDLE - 4, MIDDLE - 4)[0] == 0.5f);
   CHECK(test.Read(test.color.Get(), MIDDLE + 6, MIDDLE)[0] == 0.f);

   if (mid_scene)
   {
      // Only the first draw restores: what the game binds later stays
      test.context->VSSetConstantBuffers(LAYOUT.jitter_slot, 1, test.mapped_constants.GetAddressOf());
      test.d3d11_events.on_draw_while_off(test.context.Get());
      CHECK(Bindings(test).jitter == test.mapped_constants);
      // On again before the present: this frame's scene is over
      luma_enabled = true;
      CHECK(!state.scene_open && state.scene_done);
      CHECK(test.DrawQuad() == DrawResult::None);
      CHECK(Bindings(test).vertex_shader == test.game_vertex_shader);
      // Off across a present
      luma_enabled = false;
      MV::D3D11::EndFrame(state, true);
      CHECK(!state.active);
      luma_enabled = true;
   }
   MV::D3D11::EndFrame(state, true);
   center = {};
   for (int frame = 0; frame < 5; frame++)
   {
      const float2 motion = draw_frame(frame);
      if (frame == 4)
         CHECK(test.HasMotion({center.x, center.y, DEPTH}, {}, motion));
      MV::D3D11::EndFrame(state, true);
   }
}

// The streamed vertices stay bound between the draws
void RunStreamedTurnedOff(Test& test)
{
   CHECK(Bindings(test).previous_vertices);
   luma_enabled = false;
   test.d3d11_events.on_draw_while_off(test.context.Get());
   CHECK(!Bindings(test).previous_vertices);
   luma_enabled = true;
}

// A blend state whose description changes: another one created at a released one's address
struct ReusedBlendState final : ID3D11BlendState
{
   D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);

   HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }

   ULONG STDMETHODCALLTYPE AddRef() override { return 1; }

   ULONG STDMETHODCALLTYPE Release() override { return 1; }

   void STDMETHODCALLTYPE GetDevice(ID3D11Device**) override {}

   HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }

   HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }

   HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }

   void STDMETHODCALLTYPE GetDesc(D3D11_BLEND_DESC* result) override { *result = desc; }
};

// The blend state's classification ends with its scene: the first draw of the next one is opaque, with the last one's address
void RunReusedBlendState(Test& test)
{
   constexpr float3 OBJECT = {0.f, 0.f, DEPTH};
   constexpr float3 NEW = {-1.f, 0.f, DEPTH};
   ReusedBlendState reused;
   test.alpha_blend->GetDesc(&reused.desc);
   test.BeginScene({});
   test.BindVertexShader("VP_VS");
   test.UploadConstants(MakeConstants(OBJECT, {}), true);
   test.DrawQuad();
   test.BindPixelShader("Blended_PS");
   test.BindBlend(test.alpha_blend.Get());
   test.d3d11_events.on_bind_blend_state(test.context.Get(), &reused, nullptr, UINT_MAX);
   test.UploadConstants(MakeConstants(NEW, {}), true);
   test.DrawQuad();
   CHECK(test.state->blend_state.Get() == &reused && test.state->alpha_blended);
   CHECK(std::abs(test.ReadAt(test.state->reactive_target.Get(), NEW, {})[0] - 0.75f) < 0.01f);
   MV::D3D11::EndFrame(*test.state, true);

   reused.desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
   constexpr float3 OPAQUE_NEW = {1.f, 0.f, DEPTH};
   test.BeginScene({});
   test.d3d11_events.on_bind_blend_state(test.context.Get(), &reused, nullptr, UINT_MAX);
   test.UploadConstants(MakeConstants(OPAQUE_NEW, {}), true);
   CHECK(test.DrawQuad(6) == Luma::Game::DrawResult::Replaced);
   CHECK(!test.state->alpha_blended);
   CHECK(test.HasMotion(OPAQUE_NEW, {}, {}));
   ComPtr<ID3D11RenderTargetView> mask = Bindings(test).targets[2];
   CHECK(!mask);
   test.BindBlend(nullptr);
   test.state->blend_state.Reset(); // `reused` goes with this function
   MV::D3D11::EndFrame(*test.state, true);
}

// The dev tools' record of a shader's patch, empty without one
MV::D3D11::PatchRecord FindRecord(uint32_t hash, std::string_view patch)
{
   for (const MV::D3D11::Snapshot& snapshot : MV::D3D11::GetSnapshots())
   {
      const auto it = std::ranges::find_if(snapshot.shaders, [&](const MV::D3D11::PatchRecord& record) { return record.hash == hash && record.patch == patch; });
      if (it != snapshot.shaders.end())
         return *it;
   }
   return {};
}

// The module's live textures, each as the snapshot lists it: its name, its size and the resource the state holds
bool HasTextures(const Test& test, std::initializer_list<std::pair<std::string_view, ID3D11Texture2D*>> textures, uint32_t size)
{
   const std::vector<MV::D3D11::Snapshot> snapshots = MV::D3D11::GetSnapshots();
   return snapshots.size() == 1 && snapshots[0].masks_only == test.state->config->masks_only && std::ranges::equal(snapshots[0].textures, textures, [&](const MV::D3D11::TextureRecord& record, const auto& texture) {
      std::array<char, 64> name = {};
      UINT name_size = UINT(name.size());
      return record.name == texture.first && record.resource == texture.second && record.size == Luma::Math::uint2{size, size} &&
         SUCCEEDED(texture.second->GetPrivateData(WKPDID_D3DDebugObjectName, &name_size, name.data())) && record.name == std::string_view(name.data(), name_size);
   });
}

// A pixel shader's replacement file, compiled after its first use
void RunReplacement(Test& test)
{
   const ComPtr<ID3DBlob> blob = Compile("Replacement_PS", "ps_5_0");
   const std::span<const uint8_t> code = GetBytes(blob);
   auto compiled = std::make_shared<Luma::Shaders::CompiledShader>();
   compiled->bytecode.assign(code.begin(), code.end());
   replacement_files[test.pixel_shaders.at("Opaque_PS").first] = compiled;
   variant_generation++;
   constexpr float3 OBJECT = {0.f, 0.f, DEPTH};
   test.BeginScene({});
   test.BindVertexShader("VP_VS");
   test.UploadConstants(MakeConstants(OBJECT, {}), true);
   CHECK(test.DrawQuad() == Luma::Game::DrawResult::Replaced);
   CHECK(test.ReadAt(test.color.Get(), OBJECT, {})[0] == 1.f);
   MV::D3D11::EndFrame(*test.state, true);
   const MV::D3D11::PatchRecord pixel_record = FindRecord(test.pixel_shaders.at("Opaque_PS").first, "motion vectors");
   CHECK(pixel_record.patched && pixel_record.stage == Luma::ShaderStage::Pixel && pixel_record.variant == "replacement file");
   const MV::D3D11::PatchRecord vertex_record = FindRecord(test.vertex_shaders.at("VP_VS").first, "VS");
   CHECK(vertex_record.patched && vertex_record.stage == Luma::ShaderStage::Vertex && vertex_record.camera_offset == test.state->config->frame_camera.row * 16);
   CHECK(std::ranges::any_of(MV::D3D11::GetSnapshots()[0].shaders, [](const auto& record) { return record.variant == "previous vertices stride=12 offset=0 components=3"; }));
   CHECK(HasTextures(test, {{"mv_motion_vectors", test.state->texture.Get()}, {"mv_device_depth", test.state->device_depth.Get()}, {"mv_mask_draws", test.state->reactive_target.Get()}, {"mv_reactive", test.state->reactive.Get()}, {"mv_transparency", test.state->transparency.Get()}, {"mv_reactive_previous", test.state->reactive_previous.Get()}}, SIZE));
}

// A model in two strips drawn with one matrix, streamed at other offsets each frame
void RunStreamed(Test& test)
{
   using Function = Luma::Hooks::D3D11::Function;
   constexpr float3 MODEL = {0.f, 2.f, DEPTH};
   constexpr float2 STRIPS[2][2] = {{{-1.f, -2.f}, {1.f, -2.f}}, {{-0.9f, -2.1f}, {1.05f, -1.8f}}};
   constexpr float3 STILL = {0.f, 1.f, DEPTH};
   for (UINT frame = 0; frame < FRAMES; frame++)
   {
      const bool last = frame == FRAMES - 1;
      const float3 camera = CAMERAS[last];
      const UINT first = frame * 6;
      std::vector<float3> data(first);
      for (const float2 center : {float2{}, STRIPS[last][0], STRIPS[last][1]})
         data.append_range(MakeQuad(center));
      test.BeginScene(JITTERS[last]);
      test.UploadVertices(data);
      test.BindVertices(test.dynamic_vertices.Get());
      test.BindVertexShader("VP_VS");
      test.UploadConstants(MakeConstants(STILL, camera), true);
      CHECK(test.Draw(Function::Draw, 6, first) == Luma::Game::DrawResult::Replaced);
      test.BindVertexShader("WVP_VS");
      test.UploadConstants(MakeConstants(MODEL, camera), true);
      CHECK(test.Draw(Function::Draw, 6, first + 6) == Luma::Game::DrawResult::Replaced);
      CHECK(test.Draw(Function::Draw, 6, first + 12) == Luma::Game::DrawResult::Replaced);
      if (last)
      {
         CHECK(test.HasMotion(STILL, camera, GetMotion(STILL, CAMERAS[0], STILL, camera)));
         for (const auto& [previous, current] : {std::pair(STRIPS[0][0], STRIPS[1][0]), std::pair(STRIPS[0][1], STRIPS[1][1])})
         {
            const float3 position = {MODEL.x + current.x, MODEL.y + current.y, DEPTH};
            CHECK(test.HasMotion(position, camera, GetMotion({MODEL.x + previous.x, MODEL.y + previous.y, DEPTH}, CAMERAS[0], position, camera)));
         }
      }
      MV::D3D11::FlushVertexCopies(*test.state);
      MV::D3D11::EndFrame(*test.state, true);
   }
   // The world part of the product holds still while the camera moves
   CHECK(test.state->last_stats.inexact_matches == 0);
   CHECK(test.state->last_stats.previous_vertices == 3);
}

// A skinned object whose world matrix holds still, a new one, one that isn't skinned, a draw of another view, and blended draws whose
// vertices come from a resource
void RunSkinned(Test& test)
{
   using Luma::Game::DrawResult;
   using Function = Luma::Hooks::D3D11::Function;
   constexpr float3 SKINNED = {-1.f, 0.f, DEPTH};
   constexpr float3 BONES[2] = {{0.1f, 0.2f, 0.f}, {0.25f, 0.05f, 0.f}};
   constexpr float3 STILL = {1.f, 0.f, DEPTH};
   constexpr float3 NEW = {-1.f, -1.4f, DEPTH};
   constexpr float3 OTHER_VIEW = {0.f, 0.f, DEPTH};
   constexpr float3 MASKED = {1.f, 1.2f, DEPTH};
   constexpr float3 UNMASKED = {0.f, 1.2f, DEPTH};
   constexpr UINT RESOURCES_SLOT = LAYOUT.previous_resources_slot;
   MV::D3D11::State& state = *test.state;
   const auto create_structured = [&](std::span<const float3> data, bool dynamic, ComPtr<ID3D11ShaderResourceView>& srv) {
      const CD3D11_BUFFER_DESC desc(UINT(data.size_bytes()), D3D11_BIND_SHADER_RESOURCE, dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT, dynamic ? D3D11_CPU_ACCESS_WRITE : 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(float3));
      const D3D11_SUBRESOURCE_DATA initial = {data.data()};
      ComPtr<ID3D11Buffer> buffer;
      CHECK(SUCCEEDED(test.device->CreateBuffer(&desc, &initial, &buffer)) && SUCCEEDED(test.device->CreateShaderResourceView(buffer.Get(), nullptr, &srv)));
      return buffer;
   };
   std::array<float3, 4> palette_data = {};
   ComPtr<ID3D11ShaderResourceView> palette_srv;
   const ComPtr<ID3D11Buffer> palette = create_structured(palette_data, true, palette_srv);
   ComPtr<ID3D11ShaderResourceView> pulled_srv;
   const ComPtr<ID3D11Buffer> pulled = create_structured(MakeQuad({}), false, pulled_srv);
   const ComPtr<ID3D11BlendState> screen_blend = test.CreateBlend(D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_ONE);
   const auto upload = [&](float3 object, float3 camera, float bone, float rounding = 0.f) {
      Constants constants = MakeConstants(object, camera);
      const auto write = [&](size_t row, const Matrix44D& matrix) {
         float values[16];
         Store(values, matrix.GetTransposed());
         std::memcpy(reinterpret_cast<uint8_t*>(&constants) + row * 16, values, sizeof(values));
      };
      write(0, GetProjection() * Translate({-camera.x, -camera.y, -camera.z}));
      write(4, Translate(object));
      reinterpret_cast<float*>(&constants)[0] += rounding;
      reinterpret_cast<float*>(&constants)[8 * 4] = bone;
      test.UploadConstants(constants, true);
   };
   const auto draw_skinned = [&](float3 object, float3 camera, float3 bone_offset, UINT start) {
      palette_data[2] = bone_offset;
      D3D11_MAPPED_SUBRESOURCE mapped;
      test.context->Map(palette.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
      test.d3d11_events.on_map(test.context.Get(), palette.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, mapped);
      std::memcpy(mapped.pData, palette_data.data(), sizeof(palette_data));
      test.d3d11_events.on_unmap(test.context.Get(), palette.Get(), 0);
      test.context->Unmap(palette.Get(), 0);
      test.context->VSSetShaderResources(0, 1, palette_srv.GetAddressOf());
      upload(object, camera, 2.f);
      const DrawResult result = test.DrawQuad(start);
      ComPtr<ID3D11ShaderResourceView> left;
      test.context->VSGetShaderResources(RESOURCES_SLOT, 1, &left);
      CHECK(!left);
      return result;
   };
   const auto add = [](float3 a, float3 b) { return float3{a.x + b.x, a.y + b.y, a.z + b.z}; };
   for (size_t frame = 0; frame < FRAMES; frame++)
   {
      const bool last = frame == FRAMES - 1;
      const float3 camera = CAMERAS[last];
      const DrawResult expected = frame == 0 ? DrawResult::None : DrawResult::Replaced;
      test.BeginScene(JITTERS[last]);
      test.BindVertexShader("Skinned_VS");
      // The first draw's constants weren't followed yet
      CHECK(draw_skinned(SKINNED, camera, BONES[last], 0) == expected);
      if (last)
         CHECK(draw_skinned(NEW, camera, BONES[last], 6) == DrawResult::Replaced);
      ID3D11ShaderResourceView* const no_view = nullptr;
      test.context->VSSetShaderResources(0, 1, &no_view);
      // The same view, rounded differently
      upload(STILL, camera, -1.f, 5e-5f);
      CHECK(test.DrawQuad() == DrawResult::Replaced);
      // Another view: jittered, without motion vectors
      upload(OTHER_VIEW, add(camera, {0.01f, 0.f, 0.f}), -1.f);
      CHECK(test.DrawQuad() == DrawResult::None);
      CHECK(state.stats.rejected[size_t(MV::Reject::OtherCamera)] == (frame == 0 ? 2u : 1u));

      test.BindVertexShader("Pulled_VS");
      test.BindVertices(nullptr);
      test.context->IASetInputLayout(nullptr);
      test.context->VSSetShaderResources(1, 1, pulled_srv.GetAddressOf());
      test.BindPixelShader("Blended_PS");
      for (const auto& [blend, position] : {std::pair(screen_blend.Get(), MASKED), std::pair(test.additive_blend.Get(), UNMASKED)})
      {
         test.BindBlend(blend);
         test.UploadConstants(MakeConstants(position, camera), true);
         CHECK(test.Draw(Function::Draw, 6, 0) == DrawResult::None);
      }
      test.context->IASetInputLayout(test.input_layout.Get());
      if (last)
      {
         const float3 previous_camera = CAMERAS[0];
         const float3 previous = add(SKINNED, BONES[0]);
         const float3 current = add(SKINNED, BONES[1]);
         CHECK(test.HasMotion(current, camera, GetMotion(previous, previous_camera, current, camera)));
         const float3 unmatched = add(NEW, BONES[1]);
         CHECK(test.HasMotion(unmatched, camera, GetMotion(unmatched, previous_camera, unmatched, camera)));
         CHECK(test.HasMotion(STILL, camera, GetMotion(STILL, previous_camera, STILL, camera)));
         CHECK(test.ReadAt(state.texture.Get(), OTHER_VIEW, camera)[0] == 65504.f);
         ID3D11Texture2D* const color = test.color.Get();
         for (const float3 jittered : {OTHER_VIEW, MASKED})
            CHECK(test.ReadAt(color, jittered, camera, 4.f)[0] > 0.f && test.ReadAt(color, jittered, camera, -4.f)[0] > 0.f && test.ReadAt(color, jittered, camera, 6.f)[0] == 0.f && test.ReadAt(color, jittered, camera, -6.f)[0] == 0.f);
         const std::array<float, 4> mask = test.ReadAt(state.reactive_target.Get(), MASKED, camera);
         CHECK(std::abs(mask[0] - 0.5f / 1.5f) < 0.01f && mask[1] == 0.f);
         CHECK(test.ReadAt(state.reactive_target.Get(), UNMASKED, camera)[0] == 0.f);
         CHECK(state.stats.previous_palettes == 1 && state.stats.matched == 2 && state.stats.camera_only == 1 && state.stats.jitter_draws == 3 && state.stats.reactive_draws == 1);
         CHECK(state.previous_palette);
      }
      MV::D3D11::EndFrame(state, true);
   }
   // The cached blend state goes with the game's bindings
   CHECK(state.blend_state);
   luma_enabled = false;
   test.d3d11_events.on_draw_while_off(test.context.Get());
   CHECK(!state.blend_state);
   CHECK(Bindings(test).vertex_shader == test.game_vertex_shader);
   luma_enabled = true;
}

std::shared_ptr<const Luma::Shaders::CompiledShader> CompileVariant(const char* entry)
{
   const ComPtr<ID3DBlob> blob = Compile(entry, "ps_5_0");
   const std::span<const uint8_t> code = GetBytes(blob);
   auto compiled = std::make_shared<Luma::Shaders::CompiledShader>();
   compiled->bytecode.assign(code.begin(), code.end());
   return compiled;
}

void RunMasksOnly(Test& test)
{
   using Luma::Game::DrawResult;
   MV::D3D11::State& state = *test.state;
   const Luma::Game::D3D11::Events& hooked = test.d3d11_events;
   CHECK(hooked.on_create_shader && hooked.on_create_blend_state && hooked.on_draw_while_off);
   CHECK(!hooked.on_bind_constant_buffers && !hooked.on_map && !hooked.on_unmap && !hooked.on_update_subresource && !hooked.on_bind_vertex_buffers && !hooked.on_bind_index_buffer);
   CHECK(!hooked.on_resource_destroyed && !hooked.on_bind_blend_state && !hooked.on_bind_depth_stencil_state && !hooked.on_clear_state && !hooked.on_execute_command_list && !hooked.on_init_input_layout);
   CHECK(state.bytecode.size() == test.pixel_shaders.size());

   const ComPtr<ID3D11BlendState> premultiplied_blend = test.CreateBlend(D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
   const ComPtr<ID3D11BlendState> light_blend = test.CreateBlend(D3D11_BLEND_ONE, D3D11_BLEND_ONE);
   D3D11_BLEND_DESC blend_desc;
   test.alpha_blend->GetDesc(&blend_desc);
   CHECK(blend_desc.RenderTarget[MASK_SLOT].BlendOp == D3D11_BLEND_OP_MAX && blend_desc.RenderTarget[MASK_SLOT].RenderTargetWriteMask == 3);
   CHECK(blend_desc.RenderTarget[MASK_SLOT + 1].SrcBlend == D3D11_BLEND_SRC_ALPHA && blend_desc.RenderTarget[0].DestBlend == D3D11_BLEND_INV_SRC_ALPHA);
   CD3D11_DEPTH_STENCIL_DESC depth_desc(D3D11_DEFAULT);
   depth_desc.DepthEnable = FALSE;
   ComPtr<ID3D11DepthStencilState> no_depth_test;
   test.device->CreateDepthStencilState(&depth_desc, &no_depth_test);

   constexpr float3 ALPHA = {-1.f, 1.f, DEPTH};
   constexpr float3 ADDITIVE = {1.f, 1.f, DEPTH};
   constexpr float3 GLOW = {-1.f, -1.f, DEPTH};
   constexpr float3 OTHER = {1.f, -1.f, DEPTH};
   const auto begin = [&] {
      constexpr FLOAT BLACK[4] = {};
      test.context->ClearRenderTargetView(test.color_rtv.Get(), BLACK);
      test.context->ClearDepthStencilView(test.depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
      test.BindTargets(test.depth.Get());
      test.context->OMSetDepthStencilState(no_depth_test.Get(), 0);
      test.BindVertices(test.vertices.Get());
      test.BindVertexShader("VP_VS");
   };
   const auto draw = [&](const char* pixel_shader, ID3D11BlendState* blend, float3 position) {
      test.BindPixelShader(pixel_shader);
      test.BindBlend(blend);
      test.UploadConstants(MakeConstants(position, {}), true);
      const DrawResult result = test.DrawQuad();
      // Nothing stays bound
      std::array<ID3D11RenderTargetView*, MASK_SLOT + 1> views = {};
      ComPtr<ID3D11DepthStencilView> dsv;
      test.context->OMGetRenderTargets(UINT(views.size()), views.data(), &dsv);
      CHECK(views[0] == test.color_rtv.Get() && !views[MASK_SLOT] && dsv == test.depth);
      for (ID3D11RenderTargetView* const view : views)
      {
         if (view)
            view->Release();
      }
      CHECK(Bindings(test).pixel_shader == test.game_pixel_shader);
      return result;
   };
   const auto close = [&](ID3D11Resource* scene_color) {
      state.scene_open = false;
      state.scene_done = true;
      return MV::D3D11::PrepareMasks(state, scene_color);
   };
   const auto read_mask = [&](float3 position) {
      const std::array<float, 4> read = test.ReadAt(state.reactive_target.Get(), position, {});
      return float2{read[0], read[1]};
   };
   const auto is = [](float2 mask, float x, float y) {
      const bool equal = std::abs(mask.x - x) < 0.01f && std::abs(mask.y - y) < 0.01f;
      if (!equal)
         std::printf("mask (%f, %f), expected (%f, %f)\n", mask.x, mask.y, x, y);
      return equal;
   };

   // The scene color is known from the first upscaler run
   begin();
   MV::D3D11::OpenMaskScene(state);
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == DrawResult::None);
   CHECK(close(test.color.Get()) && state.reactive_uav && state.transparency_uav && !state.texture && !state.jitter_buffer);
   CHECK(is(read_mask(ALPHA), 0.f, 0.f));
   MV::D3D11::EndFrame(state, true);

   begin();
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), OTHER) == DrawResult::None); // Not open yet
   MV::D3D11::OpenMaskScene(state);
   CHECK(draw("Opaque_PS", nullptr, OTHER) == DrawResult::None);
   CHECK(draw("Blended_PS", light_blend.Get(), OTHER) == DrawResult::None);
   test.context->OMSetDepthStencilState(nullptr, 0);
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), OTHER) == DrawResult::None);
   test.context->OMSetDepthStencilState(no_depth_test.Get(), 0);
   CHECK(state.stats.reactive_draws == 0 && state.stats.rejected[size_t(MV::Reject::DepthTest)] == 1);
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == DrawResult::Replaced);
   CHECK(draw("Blended_PS", test.additive_blend.Get(), ADDITIVE) == DrawResult::Replaced);
   CHECK(draw("Glow_PS", premultiplied_blend.Get(), GLOW) == DrawResult::Replaced);
   CHECK(state.stats.reactive_draws == 3);
   CHECK(close(test.color.Get()));
   CHECK(HasTextures(test, {{"mv_mask_draws", state.reactive_target.Get()}, {"mv_reactive", state.reactive.Get()}, {"mv_transparency", state.transparency.Get()}}, SIZE));
   MV::D3D11::OpenMaskScene(state); // Once a frame
   CHECK(!state.scene_open);
   CHECK(is(read_mask(ALPHA), 0.75f, 0.75f));
   CHECK(is(read_mask(ADDITIVE), 0.5f / 1.5f * 0.75f, 0.f));
   CHECK(is(read_mask(GLOW), 0.75f, 0.f));
   CHECK(is(read_mask(OTHER), 0.f, 0.f));
   CHECK(test.ReadAt(test.color.Get(), ALPHA, {})[0] == 0.375f && test.ReadAt(test.color.Get(), GLOW, {})[0] == 3.f);
   MV::D3D11::EndFrame(state, true);
   const std::vector<MV::D3D11::Snapshot> snapshots = MV::D3D11::GetSnapshots();
   CHECK(snapshots.size() == 1 && snapshots[0].active && snapshots[0].shaders.size() == 3 && snapshots[0].last_stats.reactive_draws == 3);

   // A frame without a scene: last frame's masks are gone
   CHECK(close(test.color.Get()));
   CHECK(is(read_mask(ALPHA), 0.f, 0.f));
   MV::D3D11::EndFrame(state, true);

   // Nor do the masks of a scene the upscaler didn't run after reach the next one, or its last blend state's class
   begin();
   MV::D3D11::OpenMaskScene(state);
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == DrawResult::Replaced);
   MV::D3D11::EndFrame(state, true);
   MV::D3D11::OpenMaskScene(state);
   CHECK(!state.blend_state);
   CHECK(close(test.color.Get()));
   CHECK(is(read_mask(ALPHA), 0.f, 0.f));
   MV::D3D11::EndFrame(state, true);

   // The draws with a Luma variant: the game's code in place of a replacement file, a bytecode patch's own code
   const uint32_t blended_hash = test.pixel_shaders.at("Blended_PS").first;
   for (const bool file : {true, false})
   {
      (file ? replacement_files : bytecode_patches)[blended_hash] = CompileVariant("Replacement_PS");
      variant_generation++;
      begin();
      MV::D3D11::OpenMaskScene(state);
      CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == DrawResult::Replaced);
      CHECK(close(test.color.Get()));
      CHECK(is(read_mask(ALPHA), file ? 0.75f : 1.f, file ? 0.75f : 1.f));
      CHECK(test.ReadAt(test.color.Get(), ALPHA, {})[1] == (file ? 0.375f : 0.f));
      CHECK(FindRecord(blended_hash, "mask (alpha blended)").variant == (file ? "" : "bytecode patch"));
      MV::D3D11::EndFrame(state, true);
      replacement_files.clear();
      bytecode_patches.clear();
      variant_generation++;
   }

   // Luma off between two blended draws, then across a present
   begin();
   MV::D3D11::OpenMaskScene(state);
   CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == DrawResult::Replaced);
   luma_enabled = false;
   test.d3d11_events.on_draw_while_off(test.context.Get());
   CHECK(!state.scene_open && state.scene_done);
   MV::D3D11::EndFrame(state, true);
   CHECK(!state.active);
   test.d3d11_events.on_draw_while_off(test.context.Get());
   CHECK(!state.reactive_target && !state.reactive && !state.scene_color && HasTextures(test, {}, 0));
   luma_enabled = true;
   MV::D3D11::OpenMaskScene(state);
   CHECK(!state.scene_open);
   MV::D3D11::EndFrame(state, true);
   for (const bool known : {false, true})
   {
      begin();
      MV::D3D11::OpenMaskScene(state);
      CHECK(draw("Blended_PS", test.alpha_blend.Get(), ALPHA) == (known ? DrawResult::Replaced : DrawResult::None));
      CHECK(close(test.color.Get()));
      CHECK(is(read_mask(ALPHA), known ? 0.75f : 0.f, known ? 0.75f : 0.f));
      MV::D3D11::EndFrame(state, true);
   }

   // Another resolution
   const CD3D11_TEXTURE2D_DESC small_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, SIZE / 2, SIZE / 2, 1, 1, D3D11_BIND_RENDER_TARGET);
   ComPtr<ID3D11Texture2D> small_color;
   test.device->CreateTexture2D(&small_desc, nullptr, &small_color);
   CHECK(close(small_color.Get()));
   for (ID3D11Texture2D* const texture : {state.reactive_target.Get(), state.reactive.Get(), state.transparency.Get()})
   {
      D3D11_TEXTURE2D_DESC desc = {};
      texture->GetDesc(&desc);
      CHECK(desc.Width == SIZE / 2 && desc.Height == SIZE / 2);
   }
   CHECK(HasTextures(test, {{"mv_mask_draws", state.reactive_target.Get()}, {"mv_reactive", state.reactive.Get()}, {"mv_transparency", state.transparency.Get()}}, SIZE / 2));
   // A shader the module has no code of
   CHECK(!MV::D3D11::GetPatchedPixelShader(state, 0x12345678, MV::PixelPatch::MaskAlpha));
   const MV::D3D11::PatchRecord refused = FindRecord(0x12345678, "mask (alpha blended)");
   CHECK(refused.hash != 0 && !refused.patched && refused.refusal == "no bytecode");
   MV::D3D11::EndFrame(state, true);
}

void RunShutdown(Test& test)
{
   MV::D3D11::EndFrame(*test.state, false);
   CHECK(test.DrawQuad() == Luma::Game::DrawResult::None);
   ComPtr<ID3D11VertexShader> bound;
   test.context->VSGetShader(&bound, nullptr, nullptr);
   CHECK(bound == test.game_vertex_shader);
   const std::vector<MV::D3D11::Snapshot> snapshots = MV::D3D11::GetSnapshots();
   CHECK(snapshots.size() == 1 && !snapshots[0].shaders.empty());
   for (const MV::D3D11::PatchRecord& record : snapshots[0].shaders)
      CHECK(record.patched || record.hash == 0x12345678);
   MV::D3D11::ReleaseSceneResources(*test.state);
   test.events.on_destroy_device(*test.device_data);
   CHECK(!MV::D3D11::GetState(test.device.Get()) && !MV::D3D11::GetState(test.context.Get()));
   CHECK(MV::D3D11::GetSnapshots().empty());
}

// Its patch needs dgVoodoo's clip, which the compiler doesn't write: only the refusals
void CheckCoverageRefusal()
{
   const ComPtr<ID3DBlob> blob = Compile("Opaque_PS", "ps_5_0");
   const std::span<const uint8_t> code = GetBytes(blob);
   std::string error;
   CHECK(MV::Coverage::PatchPixelShader(code.data(), code.size(), &error).empty() && error.starts_with("no clip"));
}
} // namespace

int main(int argument_count, char** arguments)
{
   const int test_case = argument_count > 1 ? std::atoi(arguments[1]) : 0;
   static const MV::D3D11::Config CONFIG = MakeConfig(test_case);
   Test test;
   test.Create(CONFIG);
   switch (test_case)
   {
   case 0:
      RunObjects(test, "VP_VS", "VP_VS");
      RunCpuVertices(test);
      RunInputLayouts(test);
      RunTurnedOff(test, true);
      RunTurnedOff(test, false);
      RunReusedBlendState(test);
      RunReplacement(test);
      CheckCoverageRefusal();
      break;
   case 1:
      RunStreamed(test);
      RunStreamedTurnedOff(test);
      break;
   case 2: RunObjects(test, "WV_P_VS", "V_P_VS"); break;
   case 3: RunObjects(test, "PVT_VS", "PVT_VS"); break;
   case 4: RunMasksOnly(test); break;
   case 5: RunSkinned(test); break;
   default: CHECK(false); break;
   }
   RunShutdown(test);
   std::printf("case %d: %s\n", test_case, failures == 0 ? "passed" : "FAILED");
   return failures;
}
