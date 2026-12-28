#include "Cost.hpp"
#include "Scene.hpp"

#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
enum Phase : uint32_t
{
   CreateView, // Into a heap that isn't shader visible
   CopyOne, // CopyDescriptorsSimple of one, into the shader visible heap
   CopyTable, // CopyDescriptors of a draw's textures, from four places into one
   Map, // An upload buffer's, its constants' copy and the unmap
   Pipelines, // Another one
   RootSignature,
   Heaps, // The same ones, set again
   Arguments, // The root constant buffer and the textures' table
   Targets, // Another color target
   Barriers, // A target's, to a texture and back in turns
   Draw, // Again and again with the same state
   BoundDraw, // With constants and textures of its own, as a game's
   StateDraw, // With a viewport and a scissor
   PipelineDraw, // With another pipeline
   PHASES
};

constexpr const char* PHASE_NAMES[] = {"create_view", "copy_one", "copy_table", "map", "pipelines", "root_sig", "heaps", "arguments", "targets", "barriers", "draw", "bound_draw", "state_draw", "pipe_draw"};
static_assert(std::size(PHASE_NAMES) == PHASES);

constexpr DXGI_FORMAT COLOR = DXGI_FORMAT_R8G8B8A8_UNORM, DEPTH = DXGI_FORMAT_D32_FLOAT;
constexpr uint64_t SLOT = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT; // The constants of a draw
static_assert(sizeof(Object) <= SLOT);

struct Worker
{
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> commands;
   ComPtr<ID3D12Resource> colors[2], depth;
   ComPtr<ID3D12Resource> upload;
   ComPtr<ID3D12DescriptorHeap> target_heap, depth_heap, created_heap;
   uint32_t first_table = 0; // Its part of the shader visible heap, and of the constants
};

struct Test
{
   uint32_t operations = 0;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   uint64_t fence_value = 0;
   HANDLE event = nullptr;
   ComPtr<ID3D12RootSignature> root_signature;
   ComPtr<ID3D12PipelineState> pipelines[2];
   ComPtr<ID3D12Resource> vertices, constants;
   std::vector<ComPtr<ID3D12Resource>> textures;
   ComPtr<ID3D12DescriptorHeap> kept_heap, visible_heap, sampler_heap;
   UINT view_size = 0, target_size = 0;
   std::array<Worker, MAX_THREADS> workers;

   D3D12_CPU_DESCRIPTOR_HANDLE GetKept(uint32_t i) const { return {kept_heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i % KEPT_TEXTURES) * view_size}; }

   // The textures of draw `i`
   D3D12_CPU_DESCRIPTOR_HANDLE GetTable(const Worker& worker, uint32_t i) const
   {
      return {visible_heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(worker.first_table + i) * TEXTURES * view_size};
   }

   D3D12_GPU_DESCRIPTOR_HANDLE GetVisibleTable(const Worker& worker, uint32_t i) const
   {
      return {visible_heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(worker.first_table + i) * TEXTURES * view_size};
   }
};

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, uint64_t size)
{
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_UPLOAD};
   const D3D12_RESOURCE_DESC desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   ComPtr<ID3D12Resource> buffer;
   Check(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)), "CreateCommittedResource");
   return buffer;
}

ComPtr<ID3D12Resource> CreateTexture(ID3D12Device* device, uint32_t size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = size, .Height = size, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
   const D3D12_CLEAR_VALUE clear = {.Format = format, .DepthStencil = {format == DEPTH ? 1.f : 0.f, 0}};
   ComPtr<ID3D12Resource> texture;
   Check(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, state, flags != D3D12_RESOURCE_FLAG_NONE ? &clear : nullptr, IID_PPV_ARGS(&texture)), "CreateCommittedResource");
   return texture;
}

ComPtr<ID3D12DescriptorHeap> CreateHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count, bool visible = false)
{
   const D3D12_DESCRIPTOR_HEAP_DESC desc = {type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
   ComPtr<ID3D12DescriptorHeap> heap;
   Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
   return heap;
}

void CreatePipelines(Test& test)
{
   constexpr D3D12_DESCRIPTOR_RANGE VIEWS = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, TEXTURES, 0, 0, 0}, SAMPLER = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0};
   D3D12_ROOT_PARAMETER parameters[3] = {};
   parameters[0] = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {0, 0}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX};
   parameters[1] = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &VIEWS}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL};
   parameters[2] = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &SAMPLER}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL};
   const D3D12_ROOT_SIGNATURE_DESC root = {UINT(std::size(parameters)), parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
   const auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
   ComPtr<ID3DBlob> code, errors;
   Check(serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &code, &errors), "D3D12SerializeRootSignature");
   Check(test.device->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&test.root_signature)), "CreateRootSignature");

   constexpr D3D12_INPUT_ELEMENT_DESC POSITION = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
   for (int i = 0; i < 2; i++)
   {
      const std::vector<std::byte> vertex = CompileScene("Scene_VS", "vs_5_0", i), pixel = CompileScene("Scene_PS", "ps_5_0", i);
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {.pRootSignature = test.root_signature.Get(),
         .VS = {vertex.data(), vertex.size()},
         .PS = {pixel.data(), pixel.size()},
         .SampleMask = UINT_MAX,
         .RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE, .DepthClipEnable = TRUE},
         .DepthStencilState = {.DepthEnable = TRUE, .DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL, .DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL},
         .InputLayout = {&POSITION, 1},
         .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
         .NumRenderTargets = 1,
         .RTVFormats = {COLOR},
         .DSVFormat = DEPTH,
         .SampleDesc = {1, 0}};
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      Check(test.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&test.pipelines[i])), "CreateGraphicsPipelineState");
   }
}

void CreateResources(Test& test)
{
   ID3D12Device* const device = test.device.Get();
   constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
   Check(device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&test.queue)), "CreateCommandQueue");
   Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&test.fence)), "CreateFence");
   test.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   test.view_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   test.target_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

   test.vertices = CreateBuffer(device, sizeof(TRIANGLE));
   void* data = nullptr;
   Check(test.vertices->Map(0, nullptr, &data), "Map");
   memcpy(data, TRIANGLE, sizeof(TRIANGLE));
   test.vertices->Unmap(0, nullptr);
   const uint32_t tables = MAX_THREADS * test.operations;
   test.constants = CreateBuffer(device, tables * SLOT);
   Check(test.constants->Map(0, nullptr, &data), "Map");
   for (uint32_t i = 0; i < tables; i++)
   {
      const Object object = MakeObject(i);
      memcpy(static_cast<std::byte*>(data) + i * SLOT, &object, sizeof(object));
   }
   test.constants->Unmap(0, nullptr);

   test.kept_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, KEPT_TEXTURES);
   test.visible_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, tables * TEXTURES, true);
   for (uint32_t i = 0; i < KEPT_TEXTURES; i++)
   {
      test.textures.push_back(CreateTexture(device, 4, COLOR, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
      device->CreateShaderResourceView(test.textures.back().Get(), nullptr, test.GetKept(i));
   }
   test.sampler_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, true);
   constexpr D3D12_SAMPLER_DESC SAMPLER = {.Filter = D3D12_FILTER_ANISOTROPIC,
      .AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      .AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      .AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
      .MaxAnisotropy = 4,
      .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
      .MaxLOD = D3D12_FLOAT32_MAX};
   device->CreateSampler(&SAMPLER, test.sampler_heap->GetCPUDescriptorHandleForHeapStart());

   for (uint32_t i = 0; i < MAX_THREADS; i++)
   {
      Worker& worker = test.workers[i];
      worker.first_table = i * test.operations;
      Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&worker.allocator)), "CreateCommandAllocator");
      Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, worker.allocator.Get(), nullptr, IID_PPV_ARGS(&worker.commands)), "CreateCommandList");
      Check(worker.commands->Close(), "Close");
      worker.upload = CreateBuffer(device, SLOT);
      worker.created_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, test.operations);
      worker.target_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2);
      worker.depth_heap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1);
      D3D12_CPU_DESCRIPTOR_HANDLE target = worker.target_heap->GetCPUDescriptorHandleForHeapStart();
      for (ComPtr<ID3D12Resource>& color : worker.colors)
      {
         color = CreateTexture(device, SCENE_SIZE, COLOR, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
         device->CreateRenderTargetView(color.Get(), nullptr, target);
         target.ptr += test.target_size;
      }
      worker.depth = CreateTexture(device, SCENE_SIZE, DEPTH, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      device->CreateDepthStencilView(worker.depth.Get(), nullptr, worker.depth_heap->GetCPUDescriptorHandleForHeapStart());
   }
}

void SetRects(ID3D12GraphicsCommandList* commands)
{
   constexpr D3D12_VIEWPORT VIEWPORT = {0.f, 0.f, float(SCENE_SIZE), float(SCENE_SIZE), 0.f, 1.f};
   constexpr D3D12_RECT AREA = {0, 0, LONG(SCENE_SIZE), LONG(SCENE_SIZE)};
   commands->RSSetViewports(1, &VIEWPORT);
   commands->RSSetScissorRects(1, &AREA);
}

void Record(const Test& test, const Worker& worker, Recorder& recorder)
{
   ID3D12Device* const device = test.device.Get();
   ID3D12GraphicsCommandList* const commands = worker.commands.Get();
   recorder.Run(CreateView, [&](uint32_t i) {
      const D3D12_CPU_DESCRIPTOR_HANDLE view = {worker.created_heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * test.view_size};
      device->CreateShaderResourceView(test.textures[i % KEPT_TEXTURES].Get(), nullptr, view);
   });
   recorder.Run(CopyOne, [&](uint32_t i) { device->CopyDescriptorsSimple(1, test.GetTable(worker, i), test.GetKept(i), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); });
   recorder.Run(CopyTable, [&](uint32_t i) {
      constexpr UINT COUNT = TEXTURES;
      const D3D12_CPU_DESCRIPTOR_HANDLE table = test.GetTable(worker, i);
      D3D12_CPU_DESCRIPTOR_HANDLE sources[TEXTURES];
      for (uint32_t j = 0; j < TEXTURES; j++)
         sources[j] = test.GetKept(i * TEXTURES + j * 7);
      device->CopyDescriptors(1, &table, &COUNT, TEXTURES, sources, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   });
   recorder.Run(Map, [&](uint32_t i) {
      void* data = nullptr;
      if (FAILED(worker.upload->Map(0, nullptr, &data)))
         Fail("Map", 0);
      const Object object = MakeObject(i);
      memcpy(data, &object, sizeof(object));
      worker.upload->Unmap(0, nullptr);
   });

   const auto bind_arguments = [&](uint32_t i) {
      commands->SetGraphicsRootConstantBufferView(0, test.constants->GetGPUVirtualAddress() + (worker.first_table + i) * SLOT);
      commands->SetGraphicsRootDescriptorTable(1, test.GetVisibleTable(worker, i));
   };
   const D3D12_CPU_DESCRIPTOR_HANDLE depth = worker.depth_heap->GetCPUDescriptorHandleForHeapStart();
   const auto get_target = [&](uint32_t i) { return D3D12_CPU_DESCRIPTOR_HANDLE(worker.target_heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * test.target_size); };
   const auto draw = [&] { commands->DrawInstanced(3, 1, 0, 0); };
   Check(worker.allocator->Reset(), "Reset");
   Check(commands->Reset(worker.allocator.Get(), nullptr), "Reset");
   constexpr FLOAT BLACK[4] = {};
   for (uint32_t i = 0; i < 2; i++)
      commands->ClearRenderTargetView(get_target(i), BLACK, 0, nullptr);
   commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0, 0, nullptr);
   const D3D12_VERTEX_BUFFER_VIEW vertices = {test.vertices->GetGPUVirtualAddress(), sizeof(TRIANGLE), sizeof(TRIANGLE[0])};
   commands->IASetVertexBuffers(0, 1, &vertices);
   commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   SetRects(commands);

   // Each ends with what the draws need: the operations are an even number
   recorder.Run(Heaps, [&](uint32_t) {
      ID3D12DescriptorHeap* const heaps[] = {test.visible_heap.Get(), test.sampler_heap.Get()};
      commands->SetDescriptorHeaps(UINT(std::size(heaps)), heaps);
   });
   recorder.Run(RootSignature, [&](uint32_t) { commands->SetGraphicsRootSignature(test.root_signature.Get()); });
   commands->SetGraphicsRootDescriptorTable(2, test.sampler_heap->GetGPUDescriptorHandleForHeapStart());
   recorder.Run(Pipelines, [&](uint32_t i) { commands->SetPipelineState(test.pipelines[~i & 1].Get()); });
   recorder.Run(Arguments, bind_arguments);
   recorder.Run(Barriers, [&](uint32_t i) {
      D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {worker.colors[1].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}};
      if (i & 1)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      commands->ResourceBarrier(1, &barrier);
   });
   recorder.Run(Targets, [&](uint32_t i) {
      const D3D12_CPU_DESCRIPTOR_HANDLE target = get_target(~i & 1);
      commands->OMSetRenderTargets(1, &target, FALSE, &depth);
   });
   recorder.Run(Draw, [&](uint32_t) { draw(); });
   recorder.Run(BoundDraw, [&](uint32_t i) {
      bind_arguments(i);
      draw();
   });
   recorder.Run(StateDraw, [&](uint32_t) {
      SetRects(commands);
      draw();
   });
   recorder.Run(PipelineDraw, [&](uint32_t i) {
      commands->SetPipelineState(test.pipelines[~i & 1].Get());
      draw();
   });
   Check(commands->Close(), "Close");
}

void EndFrame(Test& test, uint32_t threads)
{
   ID3D12CommandList* lists[MAX_THREADS];
   for (uint32_t i = 0; i < threads; i++)
      lists[i] = test.workers[i].commands.Get();
   test.queue->ExecuteCommandLists(threads, lists);
   test.fence_value++;
   Check(test.queue->Signal(test.fence.Get(), test.fence_value), "Signal");
   Check(test.fence->SetEventOnCompletion(test.fence_value, test.event), "SetEventOnCompletion");
   if (WaitForSingleObject(test.event, 30'000) != WAIT_OBJECT_0)
      Fail("the GPU's work", 0);
   Check(test.device->GetDeviceRemovedReason(), "the device");
}

void CheckMessages(ID3D12Device* device)
{
   ComPtr<ID3D12InfoQueue> queue;
   Check(device->QueryInterface(IID_PPV_ARGS(&queue)), "ID3D12InfoQueue");
   uint32_t errors = 0;
   for (UINT64 i = 0; i < queue->GetNumStoredMessages(); i++)
   {
      SIZE_T size = 0;
      queue->GetMessage(i, nullptr, &size);
      std::vector<std::byte> memory(size);
      auto* const message = reinterpret_cast<D3D12_MESSAGE*>(memory.data());
      if (FAILED(queue->GetMessage(i, message, &size)) || message->Severity > D3D12_MESSAGE_SEVERITY_ERROR)
         continue;
      if (errors++ < 5)
         printf("%.*s\n", int(message->DescriptionByteLength), message->pDescription);
   }
   Report(errors == 0, "the debug layer has no errors, " + std::to_string(errors) + " found");
}
} // namespace

void RunD3D12(IDXGIAdapter1* adapter, const Mode& mode)
{
   const auto test = std::make_unique<Test>();
   test->operations = mode.validates ? 32 : 1000;
   const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
   if (mode.validates)
   {
      ComPtr<ID3D12Debug> debug;
      Check(reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(GetProcAddress(d3d12, "D3D12GetDebugInterface"))(IID_PPV_ARGS(&debug)), "D3D12GetDebugInterface");
      debug->EnableDebugLayer();
   }
   const auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"));
   Check(create(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&test->device)), "D3D12CreateDevice");
   CreatePipelines(*test);
   CreateResources(*test);
   const Scene scene = {.phases = PHASE_NAMES,
      .operations = test->operations,
      .begin_frame = [] {},
      .record = [&](uint32_t thread, Recorder& recorder) { Record(*test, test->workers[thread], recorder); },
      .end_frame = [&](uint32_t threads) { EndFrame(*test, threads); }};
   RunWarmFrames(scene, 1, 3); // Asks for the pipelines of the upgraded targets
   WaitUntilIdle();
   for (const uint32_t threads : {1u, 4u, MAX_THREADS})
      Measure(scene, mode, threads, false);
   if (mode.validates)
      CheckMessages(test->device.Get());
   CloseHandle(test->event);
}
