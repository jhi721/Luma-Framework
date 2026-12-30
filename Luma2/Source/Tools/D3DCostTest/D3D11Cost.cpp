#include "Cost.hpp"
#include "Scene.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>

#include <d3d11_1.h>
#include <d3d11sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
enum Phase : uint32_t
{
   Constants, // The same buffer, bound again
   Map, // A discard, the constants' copy and the unmap
   Resources, // Four textures
   Samplers,
   Shaders, // Another vertex and pixel shader
   States, // Another blend and depth state
   Targets, // Another color target
   Draw, // Again and again with the same state
   BoundDraw, // With constants and textures of its own, as a game's
   StateDraw, // With a viewport and a scissor
   CONTEXT_PHASES,
   // Then the same ones on deferred contexts
   CreateView = CONTEXT_PHASES * 2, // And its release
   PHASES
};

constexpr const char* PHASE_NAMES[] = {"constants", "map", "resources", "samplers", "shaders", "states", "targets", "draw", "bound_draw", "state_draw", "def_constants", "def_map", "def_resources",
   "def_samplers", "def_shaders", "def_states", "def_targets", "def_draw", "def_bound_draw", "def_state_draw", "create_view"};
static_assert(std::size(PHASE_NAMES) == PHASES);

struct Worker
{
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<ID3D11CommandList> commands;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11RenderTargetView> targets[2];
   ComPtr<ID3D11DepthStencilView> depth;
};

struct Test
{
   uint32_t operations = 0;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<ID3D11Query> query;
   ComPtr<ID3D11VertexShader> vertex_shaders[2];
   ComPtr<ID3D11PixelShader> pixel_shaders[2];
   ComPtr<ID3D11InputLayout> layout;
   ComPtr<ID3D11Buffer> vertices;
   ComPtr<ID3D11BlendState> blends[2];
   ComPtr<ID3D11DepthStencilState> depths[2];
   ComPtr<ID3D11SamplerState> samplers[2];
   ComPtr<ID3D11RasterizerState> rasterizer;
   std::vector<ComPtr<ID3D11Texture2D>> textures;
   std::vector<ComPtr<ID3D11ShaderResourceView>> views;
   std::array<Worker, MAX_THREADS> workers; // The first one's targets and constants are the immediate context's too
};

struct
{
   void (*end_frame)(ID3D11DeviceContext* context, bool motion) = nullptr;
   void (*stats)(ID3D11DeviceContext* context, MotionStats* stats) = nullptr;
} luma;

ComPtr<ID3D11Texture2D> CreateTexture(ID3D11Device* device, uint32_t size, DXGI_FORMAT format, UINT bind)
{
   const CD3D11_TEXTURE2D_DESC desc(format, size, size, 1, 1, bind);
   ComPtr<ID3D11Texture2D> texture;
   Check(device->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D");
   return texture;
}

void CreateStates(Test& test)
{
   ID3D11Device* const device = test.device.Get();
   for (int i = 0; i < 2; i++)
   {
      const std::vector<std::byte> vertex = CompileScene("Scene_VS", "vs_5_0", i), pixel = CompileScene("Scene_PS", "ps_5_0", i);
      Check(device->CreateVertexShader(vertex.data(), vertex.size(), nullptr, &test.vertex_shaders[i]), "CreateVertexShader");
      Check(device->CreatePixelShader(pixel.data(), pixel.size(), nullptr, &test.pixel_shaders[i]), "CreatePixelShader");
      if (i == 0)
      {
         constexpr D3D11_INPUT_ELEMENT_DESC POSITION = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
         Check(device->CreateInputLayout(&POSITION, 1, vertex.data(), vertex.size(), &test.layout), "CreateInputLayout");
      }
      CD3D11_BLEND_DESC blend(D3D11_DEFAULT);
      blend.RenderTarget[0].RenderTargetWriteMask = UINT8(i == 0 ? D3D11_COLOR_WRITE_ENABLE_ALL : D3D11_COLOR_WRITE_ENABLE_RED);
      Check(device->CreateBlendState(&blend, &test.blends[i]), "CreateBlendState");
      CD3D11_DEPTH_STENCIL_DESC depth(D3D11_DEFAULT);
      depth.DepthFunc = i == 0 ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_LESS;
      Check(device->CreateDepthStencilState(&depth, &test.depths[i]), "CreateDepthStencilState");
      CD3D11_SAMPLER_DESC sampler(D3D11_DEFAULT);
      sampler.Filter = D3D11_FILTER_ANISOTROPIC;
      sampler.MaxAnisotropy = i == 0 ? 4 : 8;
      sampler.AddressU = sampler.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
      Check(device->CreateSamplerState(&sampler, &test.samplers[i]), "CreateSamplerState");
   }
   CD3D11_RASTERIZER_DESC rasterizer(D3D11_DEFAULT);
   rasterizer.ScissorEnable = TRUE;
   rasterizer.CullMode = D3D11_CULL_NONE;
   Check(device->CreateRasterizerState(&rasterizer, &test.rasterizer), "CreateRasterizerState");
   const CD3D11_BUFFER_DESC desc(sizeof(TRIANGLE), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE);
   const D3D11_SUBRESOURCE_DATA data = {TRIANGLE};
   Check(device->CreateBuffer(&desc, &data, &test.vertices), "CreateBuffer");
   constexpr D3D11_QUERY_DESC QUERY = {.Query = D3D11_QUERY_EVENT};
   Check(device->CreateQuery(&QUERY, &test.query), "CreateQuery");
}

void CreateResources(Test& test)
{
   ID3D11Device* const device = test.device.Get();
   for (uint32_t i = 0; i < KEPT_TEXTURES; i++)
   {
      test.textures.push_back(CreateTexture(device, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE));
      Check(device->CreateShaderResourceView(test.textures.back().Get(), nullptr, &test.views.emplace_back()), "CreateShaderResourceView");
   }
   for (Worker& worker : test.workers)
   {
      const CD3D11_BUFFER_DESC desc(sizeof(Object), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
      Check(device->CreateBuffer(&desc, nullptr, &worker.constants), "CreateBuffer");
      Check(device->CreateDeferredContext(0, &worker.context), "CreateDeferredContext");
      for (ComPtr<ID3D11RenderTargetView>& target : worker.targets)
      {
         const auto color = CreateTexture(device, SCENE_SIZE, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
         Check(device->CreateRenderTargetView(color.Get(), nullptr, &target), "CreateRenderTargetView");
      }
      const auto depth = CreateTexture(device, SCENE_SIZE, DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
      Check(device->CreateDepthStencilView(depth.Get(), nullptr, &worker.depth), "CreateDepthStencilView");
   }
}

void SetRects(ID3D11DeviceContext* context)
{
   constexpr D3D11_VIEWPORT VIEWPORT = {0.f, 0.f, float(SCENE_SIZE), float(SCENE_SIZE), 0.f, 1.f};
   constexpr D3D11_RECT AREA = {0, 0, LONG(SCENE_SIZE), LONG(SCENE_SIZE)};
   context->RSSetViewports(1, &VIEWPORT);
   context->RSSetScissorRects(1, &AREA);
}

void Record(const Test& test, ID3D11DeviceContext* context, const Worker& worker, Recorder& recorder, uint32_t first_phase)
{
   const auto run = [&](Phase phase, auto&& work) { recorder.Run(first_phase + phase, work); };
   const auto upload = [&](uint32_t i) {
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (FAILED(context->Map(worker.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         Fail("Map", 0);
      const Object object = MakeObject(i);
      memcpy(mapped.pData, &object, sizeof(object));
      context->Unmap(worker.constants.Get(), 0);
   };
   const auto bind_textures = [&](uint32_t i) {
      ID3D11ShaderResourceView* views[TEXTURES];
      for (uint32_t j = 0; j < TEXTURES; j++)
         views[j] = test.views[(i * TEXTURES + j) % KEPT_TEXTURES].Get();
      context->PSSetShaderResources(0, TEXTURES, views);
   };
   const auto bind_shaders = [&](uint32_t i) {
      context->VSSetShader(test.vertex_shaders[i].Get(), nullptr, 0);
      context->PSSetShader(test.pixel_shaders[i].Get(), nullptr, 0);
   };
   const auto bind_states = [&](uint32_t i) {
      context->OMSetBlendState(test.blends[i].Get(), nullptr, UINT_MAX);
      context->OMSetDepthStencilState(test.depths[i].Get(), 0);
   };
   const auto bind_target = [&](uint32_t i) { context->OMSetRenderTargets(1, worker.targets[i].GetAddressOf(), worker.depth.Get()); };

   constexpr UINT STRIDE = sizeof(TRIANGLE[0]), OFFSET = 0;
   constexpr FLOAT BLACK[4] = {};
   for (const ComPtr<ID3D11RenderTargetView>& target : worker.targets)
      context->ClearRenderTargetView(target.Get(), BLACK);
   context->ClearDepthStencilView(worker.depth.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
   context->IASetInputLayout(test.layout.Get());
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->IASetVertexBuffers(0, 1, test.vertices.GetAddressOf(), &STRIDE, &OFFSET);
   context->RSSetState(test.rasterizer.Get());
   SetRects(context);

   // Each ends with what the draws need: the operations are an even number
   run(Map, upload);
   run(Constants, [&](uint32_t) { context->VSSetConstantBuffers(0, 1, worker.constants.GetAddressOf()); });
   run(Resources, bind_textures);
   run(Samplers, [&](uint32_t i) { context->PSSetSamplers(0, 1, test.samplers[~i & 1].GetAddressOf()); });
   run(Shaders, [&](uint32_t i) { bind_shaders(~i & 1); });
   run(States, [&](uint32_t i) { bind_states(~i & 1); });
   run(Targets, [&](uint32_t i) { bind_target(~i & 1); });
   run(Draw, [&](uint32_t) { context->Draw(3, 0); });
   run(BoundDraw, [&](uint32_t i) {
      upload(i);
      bind_textures(i);
      context->Draw(3, 0);
   });
   run(StateDraw, [&](uint32_t) {
      SetRects(context);
      context->Draw(3, 0);
   });
}

void WaitForGpu(Test& test)
{
   test.context->End(test.query.Get());
   HRESULT result;
   while ((result = test.context->GetData(test.query.Get(), nullptr, 0, 0)) == S_FALSE)
      SwitchToThread();
   Check(result, "the GPU's work");
}

void CheckMessages(ID3D11Device* device)
{
   ComPtr<ID3D11InfoQueue> queue;
   Check(device->QueryInterface(IID_PPV_ARGS(&queue)), "ID3D11InfoQueue");
   uint32_t errors = 0;
   for (UINT64 i = 0; i < queue->GetNumStoredMessages(); i++)
   {
      SIZE_T size = 0;
      queue->GetMessage(i, nullptr, &size);
      std::vector<std::byte> memory(size);
      auto* const message = reinterpret_cast<D3D11_MESSAGE*>(memory.data());
      if (FAILED(queue->GetMessage(i, message, &size)) || message->Severity > D3D11_MESSAGE_SEVERITY_ERROR)
         continue;
      if (errors++ < 5)
         printf("%.*s\n", int(message->DescriptionByteLength), message->pDescription);
   }
   Report(errors == 0, "the debug layer has no errors, " + std::to_string(errors) + " found");
}
} // namespace

void RunD3D11(IDXGIAdapter1* adapter, HMODULE module, const Mode& mode)
{
   const auto test = std::make_unique<Test>();
   test->operations = mode.validates ? 32 : 1000;
   const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11CreateDevice"));
   constexpr D3D_FEATURE_LEVEL LEVEL = D3D_FEATURE_LEVEL_11_1;
   Check(create(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, mode.validates ? D3D11_CREATE_DEVICE_DEBUG : 0, &LEVEL, 1, D3D11_SDK_VERSION, &test->device, nullptr, &test->context),
      "D3D11CreateDevice");
   if (module)
   {
      luma.end_frame = reinterpret_cast<decltype(luma.end_frame)>(GetProcAddress(module, "LumaCostEndFrame"));
      luma.stats = reinterpret_cast<decltype(luma.stats)>(GetProcAddress(module, "LumaCostStats"));
      if (!luma.end_frame || !luma.stats)
         Fail("the module's exports", long(GetLastError()));
   }
   CreateStates(*test);
   CreateResources(*test);
   WaitUntilIdle();

   Scene scene = {.phases = PHASE_NAMES, .operations = test->operations};
   for (const bool motion : {false, true})
   {
      if (motion && !module)
         break;
      scene.begin_frame = [&, motion] {
         if (module)
            luma.end_frame(test->context.Get(), motion);
      };
      scene.record = [&](uint32_t, Recorder& recorder) { Record(*test, test->context.Get(), test->workers[0], recorder, 0); };
      scene.end_frame = [&](uint32_t) { WaitForGpu(*test); };
      RunWarmFrames(scene, 1, 3); // Asks for the patched shaders
      WaitUntilIdle();
      Measure(scene, mode, 1, motion);
      if (motion)
      {
         luma.end_frame(test->context.Get(), true);
         MotionStats stats;
         luma.stats(test->context.Get(), &stats);
         // At least the draws of the phase whose constants all differ
         std::string text = "draws have their last constants, " + std::to_string(stats.matched) + " of " + std::to_string(stats.draws) + ", refused by reason:";
         for (const uint32_t count : stats.rejected)
            text += " " + std::to_string(count);
         Report(stats.matched >= test->operations, text);
         Report(stats.target_format == DXGI_FORMAT_R16G16B16A16_FLOAT, "the target is upgraded, its format is " + std::to_string(stats.target_format));
         luma.end_frame(test->context.Get(), false);
      }
   }
   scene.begin_frame = [] {};
   scene.record = [&](uint32_t thread, Recorder& recorder) {
      Worker& worker = test->workers[thread];
      Record(*test, worker.context.Get(), worker, recorder, CONTEXT_PHASES);
      Check(worker.context->FinishCommandList(FALSE, &worker.commands), "FinishCommandList");
      recorder.Run(CreateView, [&](uint32_t i) {
         ComPtr<ID3D11ShaderResourceView> view;
         if (FAILED(test->device->CreateShaderResourceView(test->textures[i % KEPT_TEXTURES].Get(), nullptr, &view)))
            Fail("CreateShaderResourceView", 0);
      });
   };
   scene.end_frame = [&](uint32_t threads) {
      for (Worker& worker : std::span(test->workers).first(threads))
      {
         test->context->ExecuteCommandList(worker.commands.Get(), FALSE);
         worker.commands.Reset();
      }
      WaitForGpu(*test);
   };
   for (const uint32_t threads : {1u, 4u, MAX_THREADS})
      Measure(scene, mode, threads, false);
   Check(test->device->GetDeviceRemovedReason(), "the device");
   if (mode.validates)
      CheckMessages(test->device.Get());
}
