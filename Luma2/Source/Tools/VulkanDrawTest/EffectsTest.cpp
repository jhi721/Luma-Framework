// Core's image effects on Vulkan against the same ones on D3D11, on the same gpu, from the same inputs and settings (EffectCases.hpp).
// The module (Effects.cpp) runs a case on this app's D3D11 device, then in place of the first draw or dispatch of a Vulkan frame. The second draw
// and dispatch of the frame bind nothing again, so they prove that the game's state came back. The validation layer checks the layouts.
// Usage: EffectsTest.exe nvidia|amd <the module's vulkan-1.dll>. Presents the last case until its stdin closes.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <DirectXPackedVector.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "EffectCases.hpp"

using DirectX::PackedVector::XMConvertHalfToFloat;
using Microsoft::WRL::ComPtr;

namespace {
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT;
constexpr VkImageAspectFlags DEPTH_ASPECTS = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
constexpr float SCALES[] = {0.5f, 0.25f}; // Of the game's first and second call
constexpr uint32_t KEPT = 8; // The second draw covers the last rows, the second dispatch the first group
constexpr std::array<std::array<uint32_t, 2>, 2> SIZES = {{{200, 120}, {333, 187}}}; // The second has partial groups, and odd mips

void CheckD3D(HRESULT result, const char* what)
{
   if (FAILED(result))
      Fail(what, result);
}

uint16_t ToHalf(float value)
{
   if (std::abs(value) < 1.f / 16384.f) // Below its normal numbers
      return 0;
   const uint32_t bits = std::bit_cast<uint32_t>(value);
   return uint16_t((bits >> 16 & 0x8000) | (((bits >> 23 & 255) - 112) << 10) | (bits >> 13 & 1023));
}

// ---- The inputs ----

struct Input
{
   VkFormat format;
   DXGI_FORMAT dxgi_format;
   uint32_t texel_size;
   uint32_t width, height;
   std::vector<std::byte> texels;

   template <typename T, size_t N>
   void Add(const std::array<T, N>& texel)
   {
      const auto bytes = std::as_bytes(std::span(texel));
      texels.insert(texels.end(), bytes.begin(), bytes.end());
   }
};

// Slanted bars and boxes of flat colors up to 8, over a slope: hard edges at all angles for SMAA, and bright spots for bloom
std::array<float, 3> GetColor(uint32_t x, uint32_t y)
{
   const int bar = (int(x) * 3 + int(y) * 7) % 97, box = int(x / 23 + y / 17) % 5;
   if (bar < 21)
      return {0.125f, 0.5f, 1.5f};
   if (box == 0)
      return {8.f, 4.f, 0.5f};
   if (box == 3 && (x + 2 * y) % 41 < 12)
      return {0.03125f, 0.0625f, 0.f};
   return {0.25f + float(x % 32) / 256.f, 0.25f, 0.375f};
}

std::array<Input, AO> CreateInputs(uint32_t width, uint32_t height)
{
   std::array<Input, AO> inputs = {{{VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, width, height, {}},
      {VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, width, height, {}},
      {DEPTH_FORMAT, DXGI_FORMAT_R32_FLOAT, 4, width, height, {}},
      {VK_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, 4, width, height, {}},
      {VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, 4, width, height, {}},
      {VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, width / 2, height / 2, {}}}};
   for (uint32_t y = 0; y < height; y++)
   {
      for (uint32_t x = 0; x < width; x++)
      {
         const std::array<float, 3> color = GetColor(x, y);
         const std::array<uint16_t, 4> half = {ToHalf(color[0]), ToHalf(color[1]), ToHalf(color[2]), ToHalf(1.f)};
         inputs[SOURCE].Add(half);
         if (x < width / 2 && y < height / 2)
            inputs[SMALL].Add(half);
         std::array<uint8_t, 4> encoded = {0, 0, 0, 255};
         for (size_t i = 0; i < 3; i++)
            encoded[i] = uint8_t(std::pow(color[i] / 8.f, 1.f / 2.2f) * 255.f + 0.5f);
         inputs[ENCODED].Add(encoded);
         // A floor in perspective from 2 to 20 units away, with boxes on it
         const bool is_box = (x / 40 + y / 30) % 3 == 0;
         const float view_depth = is_box ? 3.f + float(x % 40) / 20.f : 2.f + 18.f * float(height - y) / float(height);
         inputs[DEPTH].Add(std::array{(1.f / 0.1f - 1.f / view_depth) / (1.f / 0.1f - 1.f / 100.f)});
         inputs[NORMALS].Add(is_box ? std::array<int8_t, 4>{-57, 0, -113, 0} : std::array<int8_t, 4>{0, 90, -90, 0});
         inputs[VELOCITY].Add(x < width / 2 ? std::array{ToHalf(1.5f), ToHalf(-0.75f)} : std::array{ToHalf(0.f), ToHalf(0.f)});
      }
   }
   return inputs;
}

// ---- D3D11 ----

struct Outputs
{
   std::vector<uint16_t> target; // RGBA
   std::vector<uint8_t> ao;
};

struct D3D11
{
   void Create(uint32_t vendor)
   {
      // Luma's hooks are on the system's dlls once they load
      const HMODULE dxgi = LoadLibraryW(L"dxgi.dll"), d3d11 = LoadLibraryW(L"d3d11.dll");
      const auto create_factory = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
      const auto create_device = reinterpret_cast<decltype(&D3D11CreateDevice)>(GetProcAddress(d3d11, "D3D11CreateDevice"));
      ComPtr<IDXGIFactory1> factory;
      CheckD3D(create_factory(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
      ComPtr<IDXGIAdapter1> adapter;
      for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; i++)
      {
         DXGI_ADAPTER_DESC1 desc = {};
         adapter->GetDesc1(&desc);
         if (desc.VendorId == vendor)
            break;
      }
      if (!adapter)
         Fail("the gpu of this mode has no D3D11", vendor);
      CheckD3D(create_device(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &object, nullptr, &context), "D3D11CreateDevice");
      const D3D11_BUFFER_DESC desc = {sizeof(PREFILTER), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
      const D3D11_SUBRESOURCE_DATA data = {PREFILTER.data(), 0, 0};
      ComPtr<ID3D11Buffer> constants;
      CheckD3D(object->CreateBuffer(&desc, &data, &constants), "CreateBuffer");
      context->PSSetConstantBuffers(4, 1, constants.GetAddressOf());
   }

   ComPtr<ID3D11Texture2D> CreateTexture(uint32_t width, uint32_t height, DXGI_FORMAT format, UINT bind, const Input* input, bool staging = false)
   {
      const D3D11_TEXTURE2D_DESC desc = {width, height, 1, 1, format, {1, 0}, staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT, bind, staging ? UINT(D3D11_CPU_ACCESS_READ) : 0u, 0};
      const D3D11_SUBRESOURCE_DATA data = {input ? input->texels.data() : nullptr, input ? width * input->texel_size : 0, 0};
      ComPtr<ID3D11Texture2D> texture;
      CheckD3D(object->CreateTexture2D(&desc, input ? &data : nullptr, &texture), "CreateTexture2D");
      return texture;
   }

   void CreateImages(const std::array<Input, AO>& inputs)
   {
      frame = {.context = context.Get(), .width = inputs[0].width, .height = inputs[0].height};
      for (size_t i = 0; i < inputs.size(); i++)
      {
         const ComPtr<ID3D11Texture2D> texture = CreateTexture(inputs[i].width, inputs[i].height, inputs[i].dxgi_format, D3D11_BIND_SHADER_RESOURCE, &inputs[i]);
         CheckD3D(object->CreateShaderResourceView(texture.Get(), nullptr, &views[i]), "CreateShaderResourceView");
         frame.inputs[i] = views[i].Get();
      }
      target = CreateTexture(frame.width, frame.height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET, nullptr);
      ao = CreateTexture(frame.width, frame.height, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS, nullptr);
      CheckD3D(object->CreateRenderTargetView(target.Get(), nullptr, &target_view), "CreateRenderTargetView");
      CheckD3D(object->CreateUnorderedAccessView(ao.Get(), nullptr, &ao_view), "CreateUnorderedAccessView");
      frame.target = target_view.Get();
      frame.ao = ao_view.Get();
   }

   template <typename T>
   std::vector<T> Read(ID3D11Texture2D* texture, DXGI_FORMAT format, uint32_t channels)
   {
      const ComPtr<ID3D11Texture2D> staging = CreateTexture(frame.width, frame.height, format, 0, nullptr, true);
      context->CopyResource(staging.Get(), texture);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      CheckD3D(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
      std::vector<T> texels(size_t(frame.width) * frame.height * channels);
      for (uint32_t y = 0; y < frame.height; y++)
         memcpy(&texels[size_t(y) * frame.width * channels], static_cast<const std::byte*>(mapped.pData) + size_t(y) * mapped.RowPitch, sizeof(T) * frame.width * channels);
      context->Unmap(staging.Get(), 0);
      return texels;
   }

   Outputs Read() { return {Read<uint16_t>(target.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 4), Read<uint8_t>(ao.Get(), DXGI_FORMAT_R8_UNORM, 1)}; }

   ComPtr<ID3D11Device> object;
   ComPtr<ID3D11DeviceContext> context;
   std::array<ComPtr<ID3D11ShaderResourceView>, AO> views;
   ComPtr<ID3D11Texture2D> target, ao;
   ComPtr<ID3D11RenderTargetView> target_view;
   ComPtr<ID3D11UnorderedAccessView> ao_view;
   D3D11Frame frame;
};

// ---- Vulkan ----

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE; // Of the depth alone
};

Image CreateImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage)
{
   const VkImage image = CreateBoundImage(GetImageInfo(width, height, format, usage));
   return {.image = image, .view = CreateView(image, format, format == DEPTH_FORMAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT)};
}

struct Push
{
   float scale;
   uint32_t offset;
};

constexpr VkShaderStageFlags STAGES = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

// The game's objects that don't depend on the size
struct Pipelines
{
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkRenderPass pass = VK_NULL_HANDLE;
   VkPipeline draw = VK_NULL_HANDLE, dispatch = VK_NULL_HANDLE;
};

Pipelines CreatePipelines()
{
   Pipelines pipelines;
   std::array<VkDescriptorSetLayoutBinding, BINDING_COUNT> bindings;
   for (uint32_t i = 0; i < bindings.size(); i++)
      bindings[i] = {i, i == AO ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, STAGES, nullptr};
   pipelines.set_layout = CreateSetLayout(bindings);
   pipelines.layout = CreatePipelineLayout({&pipelines.set_layout, 1}, {STAGES, 0, sizeof(Push)});

   const VkAttachmentDescription attachments[] = {{.format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                                     .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                                     .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
      {.format = DEPTH_FORMAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
   const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = &depth};
   constexpr VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   constexpr VkAccessFlags READ_WRITE = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
   const VkSubpassDependency dependencies[] = {{VK_SUBPASS_EXTERNAL, 0, ALL, ALL, VK_ACCESS_MEMORY_WRITE_BIT, READ_WRITE, 0}, {0, VK_SUBPASS_EXTERNAL, ALL, ALL, VK_ACCESS_MEMORY_WRITE_BIT, READ_WRITE, 0}};
   const VkRenderPassCreateInfo pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 2,
      .pAttachments = attachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = dependencies};
   pipelines.pass = CREATE(RenderPass, pass_info);
   pipelines.draw = GraphicsPipelineState(pipelines.layout, pipelines.pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("EffectVS"), "EffectVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("EffectPS"), "EffectPS"))
                       .Create();
   pipelines.dispatch = CreateComputePipeline(pipelines.layout, LoadShader("EffectCS"), "EffectCS");
   return pipelines;
}

// The game's images and what refers to them
struct Scene
{
   uint32_t width = 0, height = 0;
   std::array<Image, BINDING_COUNT> images;
   Image target;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
   Buffer upload, readback;
   VkDeviceSize ao_offset = 0;
   bool uploaded = false;
};

Scene CreateScene(const std::array<Input, AO>& inputs, const Pipelines& pipelines)
{
   Scene scene = {.width = inputs[0].width, .height = inputs[0].height};
   VkDeviceSize size = 0;
   for (size_t i = 0; i < inputs.size(); i++)
   {
      const VkImageUsageFlags attachment = i == DEPTH ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0;
      scene.images[i] = CreateImage(inputs[i].width, inputs[i].height, inputs[i].format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | attachment);
      size += inputs[i].texels.size();
   }
   scene.images[AO] = CreateImage(scene.width, scene.height, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   scene.target = CreateImage(scene.width, scene.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   scene.upload = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   scene.ao_offset = VkDeviceSize(scene.width) * scene.height * 8;
   scene.readback = CreateBuffer(scene.ao_offset + VkDeviceSize(scene.width) * scene.height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   const VkImageView attachments[] = {scene.target.view, scene.images[DEPTH].view};
   scene.framebuffer = CreateFramebuffer(pipelines.pass, scene.width, scene.height, attachments);
   const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, BINDING_COUNT}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
   scene.set = AllocateSet(CreateSetPool(1, sizes), pipelines.set_layout);
   for (uint32_t i = 0; i < BINDING_COUNT; i++)
   {
      const VkDescriptorImageInfo info = {.imageView = scene.images[i].view,
         .imageLayout = i == AO ? VK_IMAGE_LAYOUT_GENERAL : (i == DEPTH ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)};
      const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = scene.set,
         .dstBinding = i,
         .descriptorCount = 1,
         .descriptorType = i == AO ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .pImageInfo = &info};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   }
   return scene;
}

void Upload(VkCommandBuffer commands, const Scene& scene, const std::array<Input, AO>& inputs)
{
   VkDeviceSize offset = 0;
   for (size_t i = 0; i < inputs.size(); i++)
   {
      const VkImageAspectFlags aspects = i == DEPTH ? DEPTH_ASPECTS : VK_IMAGE_ASPECT_COLOR_BIT;
      memcpy(scene.upload.data + offset, inputs[i].texels.data(), inputs[i].texels.size());
      Transition(commands, scene.images[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, aspects);
      const VkBufferImageCopy copy = {.bufferOffset = offset,
         .imageSubresource = {VkImageAspectFlags(i == DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1},
         .imageExtent = {inputs[i].width, inputs[i].height, 1}};
      vkCmdCopyBufferToImage(commands, scene.upload.buffer, scene.images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      Transition(commands, scene.images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         i == DEPTH ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, aspects);
      offset += inputs[i].texels.size();
   }
}

// A dispatch over the AO and one on its first group, a draw over the target and one on its last rows
void RecordScene(VkCommandBuffer commands, const Scene& scene, const Pipelines& pipelines)
{
   Transition(commands, scene.images[AO].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines.dispatch);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines.layout, 0, 1, &scene.set, 0, nullptr);
   constexpr Push FIRST = {SCALES[0], 0};
   vkCmdPushConstants(commands, pipelines.layout, STAGES, 0, sizeof(FIRST), &FIRST);
   vkCmdDispatch(commands, (scene.width + 7) / 8, (scene.height + 7) / 8, 1);
   Transition(commands, scene.images[AO].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
   vkCmdPushConstants(commands, pipelines.layout, STAGES, 0, sizeof(float), &SCALES[1]);
   vkCmdDispatch(commands, 1, 1, 1);
   Transition(commands, scene.images[AO].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

   Transition(commands, scene.images[DEPTH].image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, DEPTH_ASPECTS);
   const VkClearValue clears[2] = {};
   const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pipelines.pass,
      .framebuffer = scene.framebuffer,
      .renderArea = {{0, 0}, {scene.width, scene.height}},
      .clearValueCount = 2,
      .pClearValues = clears};
   vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines.draw);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines.layout, 0, 1, &scene.set, 0, nullptr);
   const VkViewport viewport = {0.f, 0.f, float(scene.width), float(scene.height), 0.f, 1.f};
   vkCmdSetViewport(commands, 0, 1, &viewport);
   vkCmdSetScissor(commands, 0, 1, &begin.renderArea);
   vkCmdPushConstants(commands, pipelines.layout, STAGES, 0, sizeof(FIRST), &FIRST);
   vkCmdDraw(commands, 3, 1, 0, 0);
   const VkRect2D last_rows = {{0, int32_t(scene.height - KEPT)}, {scene.width, KEPT}};
   vkCmdSetScissor(commands, 0, 1, &last_rows);
   vkCmdPushConstants(commands, pipelines.layout, STAGES, 0, sizeof(float), &SCALES[1]);
   vkCmdDraw(commands, 3, 1, 0, 0);
   vkCmdEndRenderPass(commands);
   Transition(commands, scene.images[DEPTH].image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, DEPTH_ASPECTS);

   CopyToBuffer(commands, scene.target.image, scene.width, scene.height, scene.readback);
   CopyToBuffer(commands, scene.images[AO].image, scene.width, scene.height, scene.readback, scene.ao_offset);
}

// ---- The comparison ----

// The largest difference of the texels the effect wrote. Those of the game's calls must be exact.
void Compare(const std::string& name, EffectCase effect, const Scene& scene, const std::array<Input, AO>& inputs, const Outputs& wanted)
{
   const EffectInfo& info = EFFECTS[size_t(effect)];
   const auto* target = reinterpret_cast<const uint16_t*>(scene.readback.data);
   const auto* ao = reinterpret_cast<const uint8_t*>(scene.readback.data + scene.ao_offset);
   const auto* source = reinterpret_cast<const uint16_t*>(inputs[SOURCE].texels.data());
   const bool draws = !info.refused && !IsDispatch(effect), dispatches = !info.refused && (IsDispatch(effect) || effect == EffectCase::Last);
   float largest = 0.f, largest_ao = 0.f, least = INFINITY, most = -INFINITY;
   size_t wrong = 0, wrong_game = 0;
   for (uint32_t y = 0; y < scene.height; y++)
   {
      for (uint32_t x = 0; x < scene.width; x++)
      {
         const size_t texel = size_t(y) * scene.width + x;
         const bool is_second_draw = y >= scene.height - KEPT, is_second_dispatch = x < KEPT && y < KEPT;
         for (size_t i = texel * 4; i < texel * 4 + 4; i++)
         {
            const float found = XMConvertHalfToFloat(target[i]);
            if (!draws || is_second_draw)
            {
               wrong_game += found != XMConvertHalfToFloat(source[i]) * SCALES[is_second_draw];
               continue;
            }
            const float difference = std::abs(found - XMConvertHalfToFloat(wanted.target[i]));
            wrong += !(difference <= info.tolerance); // NaNs too
            largest = std::max(largest, difference);
            least = std::min(least, found);
            most = std::max(most, found);
         }
         if (!dispatches || is_second_dispatch)
         {
            wrong_game += std::abs(float(ao[texel]) - 255.f * SCALES[is_second_dispatch]) > 1.f;
            continue;
         }
         const float difference = std::abs(float(ao[texel]) - float(wanted.ao[texel])) / 255.f;
         wrong += difference > (draws ? AO_TOLERANCE : info.tolerance);
         largest_ao = std::max(largest_ao, difference);
         if (!draws)
         {
            least = std::min(least, float(ao[texel]) / 255.f);
            most = std::max(most, float(ao[texel]) / 255.f);
         }
      }
   }
   char text[200];
   if (draws || dispatches)
   {
      snprintf(text, sizeof(text), "up to %.4g and %.4g from D3D11's, %zu channels over the tolerance, values from %.4g to %.4g", largest, largest_ao, wrong, least, most);
      Report(wrong <= info.flips && least < most, name, text);
   }
   if (wrong_game || info.refused)
      Report(wrong_game == 0, name + ", the game's own calls", std::to_string(wrong_game) + " wrong channels");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc != 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   const uint32_t vendor = strcmp(argv[1], "amd") == 0 ? 0x1002 : 0x10DE;
   SetEnvironmentVariableA("LUMA_TEST_EFFECTS", "1"); // The module's events
   const HMODULE luma = LoadLibraryA(argv[2]);
   const auto is_ready = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaEffectsReady"));
   const auto set_effect = reinterpret_cast<void (*)(int)>(GetProcAddress(luma, "LumaEffectsSet"));
   const auto get_result = reinterpret_cast<int (*)()>(GetProcAddress(luma, "LumaEffectsResult"));
   const auto run_d3d11 = reinterpret_cast<bool (*)(const D3D11Frame*)>(GetProcAddress(luma, "LumaEffectsRunD3D11"));
   if (!is_ready || !set_effect || !get_result || !run_d3d11)
      Fail("the module isn't this test's", GetLastError());

   CreateInstance("Luma effects test", VK_API_VERSION_1_0, &OnMessage);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan effects test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* SWAPCHAIN_EXTENSION = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
   const VkPhysicalDeviceFeatures features = {.shaderStorageImageExtendedFormats = VK_TRUE}; // The AO's r8
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = &SWAPCHAIN_EXTENSION,
      .pEnabledFeatures = &features});
   const VkQueue queue = GetQueue(family);
   D3D11 d3d11;
   d3d11.Create(vendor);

   const Pipelines pipelines = CreatePipelines();
   const VkCommandBuffer commands = AllocateCommands(CreateCommandPool(family));
   const VkSemaphore acquired = CreateSemaphoreObject();
   const VkFence fence = CreateFence();

   std::array<Input, AO> inputs;
   Scene scene;
   const auto draw_frame = [&] {
      PumpMessages();
      const uint32_t index = swapchain.Acquire(acquired);
      Begin(commands);
      if (!scene.uploaded)
         Upload(commands, scene, inputs);
      scene.uploaded = true;
      RecordScene(commands, scene, pipelines);
      ClearForPresent(commands, swapchain.images[index]);
      End(commands);
      Submit(queue, commands, acquired, swapchain.rendered[index], fence);
      WaitAndReset(fence);
      Present(queue, swapchain.handle, index, swapchain.rendered[index]);
      CheckD3D(d3d11.object->GetDeviceRemovedReason(), "a lost D3D11 device");
   };

   WatchStdin();

   for (const auto& [width, height] : SIZES)
   {
      const std::string size = std::to_string(width) + "x" + std::to_string(height) + ", ";
      swapchain.Create(width, height);
      inputs = CreateInputs(width, height);
      scene = CreateScene(inputs, pipelines);
      d3d11.CreateImages(inputs);
      set_effect(int(EffectCase::Off));
      // Luma compiles its shaders before the first frame, or in the background of the first ones
      for (const uint64_t start = GetTickCount64(); !is_ready() && GetTickCount64() - start < 30000;)
         draw_frame();
      if (!is_ready())
         Fail("the module's shaders on both APIs", 0);
      for (int i = 0; i < int(EffectCase::Count); i++)
      {
         const EffectInfo& info = EFFECTS[i];
         set_effect(i);
         const bool drawn = run_d3d11(&d3d11.frame);
         const Outputs wanted = drawn ? d3d11.Read() : Outputs();
         set_effect(i);
         draw_frame();
         const int result = get_result();
         const int expected = i == int(EffectCase::Off) ? -1 : !info.refused;
         if (drawn != !info.refused || result != expected)
         {
            Report(false, size + info.name, "D3D11 returned " + std::to_string(drawn) + ", Vulkan " + std::to_string(result));
            continue;
         }
         Compare(size + info.name, EffectCase(i), scene, inputs, wanted);
      }
   }
   printf("ready, %d failures\n", failures);
   fflush(stdout);
   while (!quit)
   {
      set_effect(int(EffectCase::Last));
      draw_frame();
   }
   DestroyDevice(swapchain.handle);
   EndApp();
}
