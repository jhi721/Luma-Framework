// Luma_ACV_Upscaler.hlsl on WARP, against a reference of its own, in doubles. Built and run by Check.py.
// Usage: ShaderCheck.exe <vertex shader> <inputs_ps> <encode_ps>, compiled. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
constexpr float NOT_A_NUMBER = std::numeric_limits<float>::quiet_NaN();
constexpr float INFINITY_F = std::numeric_limits<float>::infinity();
constexpr double MAX_LINEAR = 10000.0 / 80.0;
constexpr double QUARTER_STEP = 0.25 / 1023.0; // Of 10 bits
constexpr double SMALLEST_HALF = 1.0 / (1 << 24); // Above 0: 0.000005 nits, 0.29 of a 10 bit step of PQ

using Float4 = std::array<float, 4>;
using Image = std::vector<Float4>;
using Matrix = std::array<std::array<double, 4>, 4>; // Rows

int failures = 0;

void Check(bool passed, const std::string& name, const std::string& detail = {})
{
   std::printf("  %s %s%s%s\n", passed ? "ok  " : "FAIL", name.c_str(), detail.empty() ? "" : ": ", detail.c_str());
   failures += passed ? 0 : 1;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("%s failed (0x%08lX)\n", what, result);
   std::exit(1);
}

// ---- Drawing ----

// As b0 of inputs_ps and encode_ps
struct Inputs
{
   float previous_x[4] = {1, 0, 0, 0};
   float previous_y[4] = {0, 1, 0, 0};
   float previous_w[4] = {0, 0, 1, 0};
   float size[4] = {};
   float far_depth = 32264;
   float near_plane = 0.1f;
   float inverse_far_depth = 1.0f / 32264;
   float has_motion_vectors = 1;
   float is_pq = 1;
   float max_reactive = 1;
   float unused[2] = {};
};

static_assert(sizeof(Inputs) == 24 * sizeof(float));

struct Encode
{
   float is_pq = 1;
   float noise = 0;
   float seed = 0;
   float unused = 0;
};

ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;
ComPtr<ID3D11VertexShader> vertex_shader;
ComPtr<ID3D11PixelShader> inputs_shader;
ComPtr<ID3D11PixelShader> encode_shader;

struct Texture
{
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11ShaderResourceView> view;
};

Texture Create(UINT width, UINT height, DXGI_FORMAT format, const void* texels, UINT texel_size, UINT bind = D3D11_BIND_SHADER_RESOURCE)
{
   const CD3D11_TEXTURE2D_DESC desc(format, width, height, 1, 1, bind);
   const D3D11_SUBRESOURCE_DATA data = {texels, width * texel_size, 0};
   Texture made;
   CheckResult(device->CreateTexture2D(&desc, texels ? &data : nullptr, &made.texture), "CreateTexture2D");
   CheckResult(device->CreateShaderResourceView(made.texture.Get(), nullptr, &made.view), "CreateShaderResourceView");
   return made;
}

Texture CreateColor(UINT width, const Image& image) { return Create(width, UINT(image.size()) / width, DXGI_FORMAT_R32G32B32A32_FLOAT, image.data(), sizeof(Float4)); }

Texture CreateFloat(UINT width, const std::vector<float>& texels) { return Create(width, UINT(texels.size()) / width, DXGI_FORMAT_R32_FLOAT, texels.data(), sizeof(float)); }

Texture CreateBytes(UINT width, const std::vector<std::array<uint8_t, 4>>& texels) { return Create(width, UINT(texels.size()) / width, DXGI_FORMAT_R8G8B8A8_UNORM, texels.data(), 4); }

double FromHalf(uint16_t half)
{
   const int exponent = (half >> 10) & 31, mantissa = half & 1023;
   const double sign = half & 0x8000 ? -1.0 : 1.0;
   if (exponent == 31)
      return mantissa ? NOT_A_NUMBER : sign * INFINITY_F;
   return sign * (exponent ? std::ldexp(1024 + mantissa, exponent - 25) : std::ldexp(mantissa, -24));
}

// The texels of a target, 0 for the channels it doesn't have
Image Read(ID3D11Texture2D* texture)
{
   D3D11_TEXTURE2D_DESC desc;
   texture->GetDesc(&desc);
   desc.Usage = D3D11_USAGE_STAGING;
   desc.BindFlags = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> staging;
   CheckResult(device->CreateTexture2D(&desc, nullptr, &staging), "CreateTexture2D (staging)");
   context->CopyResource(staging.Get(), texture);
   D3D11_MAPPED_SUBRESOURCE mapped;
   CheckResult(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
   Image image(size_t(desc.Width) * desc.Height, Float4{});
   for (UINT y = 0; y < desc.Height; y++)
   {
      const auto* row = static_cast<const std::byte*>(mapped.pData) + size_t(y) * mapped.RowPitch;
      for (UINT x = 0; x < desc.Width; x++)
      {
         Float4& texel = image[size_t(y) * desc.Width + x];
         const auto read_floats = [&](size_t channels) { std::memcpy(texel.data(), row + x * channels * sizeof(float), channels * sizeof(float)); };
         const auto read_halves = [&](size_t channels) {
            for (size_t i = 0; i < channels; i++)
            {
               uint16_t half;
               std::memcpy(&half, row + (x * channels + i) * sizeof(half), sizeof(half));
               texel[i] = float(FromHalf(half));
            }
         };
         switch (desc.Format)
         {
         case DXGI_FORMAT_R32G32B32A32_FLOAT: read_floats(4); break;
         case DXGI_FORMAT_R32G32_FLOAT: read_floats(2); break;
         case DXGI_FORMAT_R32_FLOAT: read_floats(1); break;
         case DXGI_FORMAT_R16G16B16A16_FLOAT: read_halves(4); break;
         case DXGI_FORMAT_R16G16_FLOAT: read_halves(2); break;
         case DXGI_FORMAT_R8_UNORM: texel[0] = float(std::to_integer<int>(row[x])) / 255.0f; break;
         default: std::abort();
         }
      }
   }
   context->Unmap(staging.Get(), 0);
   return image;
}

// Every target holds rubbish before the draw, as the game's do
std::vector<Texture> Draw(ID3D11PixelShader* shader, UINT width, UINT height, std::span<const std::byte> constants, std::initializer_list<const Texture*> sources, std::initializer_list<DXGI_FORMAT> formats)
{
   const CD3D11_BUFFER_DESC desc(UINT(constants.size()), D3D11_BIND_CONSTANT_BUFFER);
   const D3D11_SUBRESOURCE_DATA data = {constants.data(), 0, 0};
   ComPtr<ID3D11Buffer> buffer;
   CheckResult(device->CreateBuffer(&desc, &data, &buffer), "CreateBuffer");
   std::vector<Texture> targets;
   std::vector<ComPtr<ID3D11RenderTargetView>> views;
   std::vector<ID3D11RenderTargetView*> bound;
   for (const DXGI_FORMAT format : formats)
   {
      targets.push_back(Create(width, height, format, nullptr, 0, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET));
      CheckResult(device->CreateRenderTargetView(targets.back().texture.Get(), nullptr, &views.emplace_back()), "CreateRenderTargetView");
      constexpr float RUBBISH[] = {0.7f, 0.7f, 0.7f, 0.7f};
      context->ClearRenderTargetView(views.back().Get(), RUBBISH);
      bound.push_back(views.back().Get());
   }
   std::vector<ID3D11ShaderResourceView*> views_read;
   for (const Texture* source : sources)
      views_read.push_back(source ? source->view.Get() : nullptr);

   context->ClearState();
   const CD3D11_VIEWPORT viewport(0.0f, 0.0f, float(width), float(height));
   context->RSSetViewports(1, &viewport);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   context->VSSetShader(vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(shader, nullptr, 0);
   context->PSSetConstantBuffers(0, 1, buffer.GetAddressOf());
   context->PSSetShaderResources(0, UINT(views_read.size()), views_read.data());
   context->OMSetRenderTargets(UINT(bound.size()), bound.data(), nullptr);
   context->Draw(4, 0);
   context->ClearState();
   return targets;
}

struct InputImages
{
   Texture color_texture; // R16G16B16A16_FLOAT, as in the mod
   Image color, motion, depth, reactive;
};

// `exact`: the motion in 32 bits, else in the mod's format. The color is always in the mod's: the shader allows for how that one is rounded.
InputImages DrawInputs(UINT width, UINT height, const Inputs& constants, std::initializer_list<const Texture*> sources, bool exact = true)
{
   const std::vector<Texture> targets = Draw(inputs_shader.Get(), width, height, std::as_bytes(std::span(&constants, 1)), sources,
      {DXGI_FORMAT_R16G16B16A16_FLOAT, exact ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UNORM});
   return {targets[0], Read(targets[0].texture.Get()), Read(targets[1].texture.Get()), Read(targets[2].texture.Get()), Read(targets[3].texture.Get())};
}

struct EncodeImages
{
   Image color, history, mask;
};

EncodeImages DrawEncode(UINT width, UINT height, const Encode& constants, const Texture& source, bool exact = true)
{
   const DXGI_FORMAT format = exact ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
   const std::vector<Texture> targets = Draw(encode_shader.Get(), width, height, std::as_bytes(std::span(&constants, 1)), {&source}, {format, format, DXGI_FORMAT_R8_UNORM});
   return {Read(targets[0].texture.Get()), Read(targets[1].texture.Get()), Read(targets[2].texture.Get())};
}

Inputs MakeInputs(UINT width, UINT height)
{
   Inputs inputs;
   const float size[] = {float(width), float(height), 1.0f / float(width), 1.0f / float(height)};
   std::ranges::copy(size, inputs.size);
   return inputs;
}

bool IsFinite(const Image& image, size_t channels)
{
   return std::ranges::all_of(image, [&](const Float4& texel) { return std::all_of(texel.begin(), texel.begin() + channels, [](float value) { return std::isfinite(value); }); });
}

// ---- The reference's transfer functions ----

// SMPTE ST 2084, to and from 1.0 = 80 nits
double DecodePQ(double signal)
{
   const double power = std::pow(signal, 32.0 / 2523.0);
   return 10000.0 / 80.0 * std::pow(std::max(power - 107.0 / 128.0, 0.0) / (2413.0 / 128.0 - 2392.0 / 128.0 * power), 8192.0 / 1305.0);
}

double EncodePQ(double linear)
{
   const double power = std::pow(linear * 80.0 / 10000.0, 1305.0 / 8192.0);
   return std::pow((107.0 / 128.0 + 2413.0 / 128.0 * power) / (1.0 + 2392.0 / 128.0 * power), 2523.0 / 32.0);
}

double DecodeSRGB(double signal) { return signal <= 0.04045 ? signal / 12.92 : std::pow((signal + 0.055) / 1.055, 2.4); }

double EncodeSRGB(double linear) { return linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055; }

// ---- Color ----

void TestTransferFunctions()
{
   Check(std::abs(DecodePQ(1.0) - 125.0) < 1e-9 && std::abs(EncodePQ(100.0 / 80.0) - 0.508078) < 1e-6, "the reference: PQ's 10000 and 100 nits");
   // Every 16 bit float from 0 to 1, what the game's texture can hold
   constexpr UINT WIDTH = 128, HEIGHT = 121, COUNT = 0x3C00 + 1;
   Image image(WIDTH * HEIGHT, Float4{1, 1, 1, 1});
   for (UINT i = 0; i < COUNT; i++)
      image[i] = {float(FromHalf(uint16_t(i))), float(FromHalf(uint16_t(COUNT - 1 - i))), float(FromHalf(uint16_t((i * 7) % COUNT))), 0.1f};
   const Texture source = CreateColor(WIDTH, image);
   for (const bool is_pq : {true, false})
   {
      const std::string name = is_pq ? "PQ" : "sRGB";
      const auto decode = is_pq ? DecodePQ : DecodeSRGB;
      const auto encode = is_pq ? EncodePQ : EncodeSRGB;
      Inputs inputs = MakeInputs(WIDTH, HEIGHT);
      inputs.is_pq = is_pq;
      const Encode output = {.is_pq = float(is_pq)};
      const InputImages made = DrawInputs(WIDTH, HEIGHT, inputs, {&source, nullptr, nullptr, nullptr, nullptr});
      const EncodeImages encoded = DrawEncode(WIDTH, HEIGHT, output, made.color_texture);
      const EncodeImages stored = DrawEncode(WIDTH, HEIGHT, output, made.color_texture, false);
      double decode_error = 0, encode_error = 0, return_error = 0, stored_error = 0;
      bool has_alpha = true, has_black = true;
      for (size_t i = 0; i < image.size(); i++)
      {
         for (size_t channel = 0; channel < 3; channel++)
         {
            const double signal = image[i][channel];
            if (decode(signal) < SMALLEST_HALF)
            {
               has_black &= made.color[i][channel] == 0 && encoded.color[i][channel] < 1e-6 && signal < 0.3 / 1023;
               continue;
            }
            // In steps of the signal, as the decoded value's own are another size everywhere
            decode_error = std::max(decode_error, std::abs(encode(made.color[i][channel]) - signal));
            encode_error = std::max(encode_error, std::abs(encoded.color[i][channel] - encode(made.color[i][channel])));
            return_error = std::max(return_error, std::abs(encoded.color[i][channel] - signal));
            stored_error = std::max(stored_error, std::abs(stored.color[i][channel] - signal));
         }
         has_alpha &= made.color[i][3] == 1;
      }
      const auto steps = [](double error) { return std::format("{:.3f} of a 10 bit step", error * 1023); };
      Check(decode_error < QUARTER_STEP, name + " decoded into a 16 bit float texture", steps(decode_error));
      Check(encode_error < QUARTER_STEP / 4, name + " encoded", steps(encode_error));
      Check(return_error < QUARTER_STEP, name + " there and back", steps(return_error));
      Check(stored_error < 2.5 * QUARTER_STEP, name + " there and back into the game's 16 bit float target, whose steps are half a 10 bit one", steps(stored_error));
      Check(made.color[0][0] == 0 && std::abs(made.color[COUNT - 1][0] - decode(1.0)) < decode(1.0) * 1e-4, name + ": 0 and 1 decoded", std::format("{} and {}", made.color[0][0], made.color[COUNT - 1][0]));
      Check(encoded.color[0][0] < 1e-6 && encoded.color[0][0] >= 0 && std::abs(encoded.color[COUNT - 1][0] - 1) < 1e-5, name + ": and back", std::format("{:.1e} and {}", encoded.color[0][0], encoded.color[COUNT - 1][0]));
      Check(has_black, name + ": 0 for what is under a 16 bit float's smallest value, less than 0.3 of a 10 bit step");
      Check(has_alpha, name + ": an alpha of 1, whatever the game's");
   }
}

// What a color has to become, by channel
double GetExpected(float signal, bool is_pq)
{
   if (!std::isfinite(signal) || signal < 0)
      return 0;
   return is_pq ? DecodePQ(std::min(signal, 1.0f)) : std::min(DecodeSRGB(signal), MAX_LINEAR);
}

void TestBadColors()
{
   const std::vector<float> values = {0.5f, NOT_A_NUMBER, INFINITY_F, -INFINITY_F, -1.0f, -0.0f, 0.0f, 65504.0f, -65504.0f, 1.0f, 3e38f, 0.02f};
   const std::vector<float> alphas = {0.0f, 1.0f, 0.4f, 0.6f, NOT_A_NUMBER, -1.0f, 65504.0f};
   const UINT width = UINT(values.size()), height = UINT(values.size() * alphas.size());
   Image colors, dithers;
   for (UINT y = 0; y < height; y++)
   {
      for (UINT x = 0; x < width; x++)
      {
         const size_t row = y % values.size();
         colors.push_back({values[x], values[(x + 1) % width], values[(x + 2) % width], NOT_A_NUMBER});
         dithers.push_back({values[row], values[(row + 3) % width], values[(row + 5) % width], alphas[y / values.size()]});
      }
   }
   const Texture color = CreateColor(width, colors), dither = CreateColor(width, dithers);
   for (const bool is_pq : {true, false})
   {
      const std::string name = is_pq ? "PQ" : "sRGB";
      Inputs inputs = MakeInputs(width, height);
      inputs.is_pq = is_pq;
      for (const bool has_dither : {true, false})
      {
         const InputImages made = DrawInputs(width, height, inputs, {&color, nullptr, nullptr, nullptr, has_dither ? &dither : nullptr});
         double error = 0;
         bool is_valid = IsFinite(made.color, 4);
         for (size_t i = 0; i < made.color.size(); i++)
         {
            const Float4& expected = has_dither && dithers[i][3] > 0.5f ? dithers[i] : colors[i];
            for (size_t channel = 0; channel < 3; channel++)
            {
               is_valid &= made.color[i][channel] >= 0 && made.color[i][channel] <= MAX_LINEAR;
               const double value = GetExpected(expected[channel], is_pq);
               error = std::max(error, std::abs(made.color[i][channel] - value) / std::max(value, 1e-3));
            }
         }
         const std::string what = has_dither ? ", the dither blend where its alpha is 1" : ", without a dither blend";
         Check(is_valid, name + what + ": finite, 0 to 10000 nits");
         Check(error < 1e-3, name + what + ": the right texture, 0 for what isn't a color", std::format("off by {:.1e}", error));
      }
   }
}

// ---- Motion ----

// As the game's shader, 0xA72D654C: the UV's motion, current - previous. The bias stands for its rounding.
double DecodeMotion(double high, double low) { return std::copysign(0.2 * std::pow(std::min(std::abs((high + low) / 2047.0 - 1.0), 1.0), 4.0), (high + low) - 2047.0); }

std::array<double, 2> DecodeMotion(const std::array<uint8_t, 4>& bytes)
{
   const double g = bytes[1] / 255.0 * 15.9375 + 1e-9;
   return {DecodeMotion(bytes[0] / 255.0 * 4080.0, std::floor(g)), DecodeMotion(std::floor((g - std::floor(g)) * 4096.0 + 0.5), bytes[2])};
}

void TestMotionVectors()
{
   constexpr UINT SIZE = 256;
   constexpr double WIDTH = 3840, HEIGHT = 2160;
   Inputs inputs = MakeInputs(UINT(WIDTH), UINT(HEIGHT));
   const Texture depth = CreateFloat(SIZE, std::vector<float>(SIZE * SIZE, 10.0f));
   double error = 0, stored_error = 0;
   bool has_zero = false, zeros = true;
   for (const uint8_t b : std::initializer_list<uint8_t>{0, 1, 37, 127, 128, 254, 255})
   {
      std::vector<std::array<uint8_t, 4>> texels;
      for (UINT i = 0; i < SIZE * SIZE; i++)
         texels.push_back({uint8_t(i % SIZE), uint8_t(i / SIZE), b, uint8_t(i * 31)});
      const Texture motion = CreateBytes(SIZE, texels);
      const Image made = DrawInputs(SIZE, SIZE, inputs, {nullptr, &motion, &depth, nullptr, nullptr}).motion;
      const Image stored = DrawInputs(SIZE, SIZE, inputs, {nullptr, &motion, &depth, nullptr, nullptr}, false).motion;
      for (size_t i = 0; i < texels.size(); i++)
      {
         const auto uv = DecodeMotion(texels[i]);
         const double expected[] = {-uv[0] * WIDTH, -uv[1] * HEIGHT};
         for (size_t axis = 0; axis < 2; axis++)
         {
            error = std::max(error, std::abs(made[i][axis] - expected[axis]));
            stored_error = std::max(stored_error, std::abs(stored[i][axis] - expected[axis]) / std::max(std::abs(expected[axis]), 1.0));
            const int code = axis == 0 ? texels[i][0] * 16 + texels[i][1] / 16 : texels[i][1] % 16 * 256 + texels[i][2];
            has_zero |= code == 2047;
            zeros &= (code == 2047) == (made[i][axis] == 0) || (code != 2047 && std::abs(expected[axis]) < 1e-9);
         }
      }
   }
   Check(error < 2e-3, "motion vectors of every r and g, with 7 b", std::format("off by {:.1e} pixels at most", error));
   Check(stored_error < 1e-3, "and in the mod's 16 bit floats", std::format("relative {:.1e}", stored_error));
   Check(has_zero && zeros, "code 2047, and no other, is exactly 0");

   // The code of an object that went 38.4 pixels to the right and 21.6 down: 0.01 of the image each
   const int code = int(std::lround((std::pow(0.01 / 0.2, 0.25) + 1.0) * 2047.0));
   const Texture right = CreateBytes(1, {{uint8_t(code >> 4), uint8_t((code & 15) << 4 | code >> 8), uint8_t(code & 255), 0}});
   const Texture near_depth = CreateFloat(1, {10.0f});
   const Float4 moved = DrawInputs(1, 1, inputs, {nullptr, &right, &near_depth, nullptr, nullptr}).motion[0];
   Check(std::abs(moved[0] + 38.4) < 0.1 && std::abs(moved[1] + 21.6) < 0.1, "an object going right and down: to the left and up, where it was", std::format("{:.2f}, {:.2f}", moved[0], moved[1]));
}

Matrix Multiply(const Matrix& a, const Matrix& b)
{
   Matrix made = {};
   for (size_t row = 0; row < 4; row++)
      for (size_t column = 0; column < 4; column++)
         for (size_t i = 0; i < 4; i++)
            made[row][column] += a[row][i] * b[i][column];
   return made;
}

std::array<double, 4> Transform(const Matrix& matrix, const std::array<double, 4>& vector)
{
   std::array<double, 4> made = {};
   for (size_t row = 0; row < 4; row++)
      for (size_t i = 0; i < 4; i++)
         made[row] += matrix[row][i] * vector[i];
   return made;
}

// A camera that looks along z, x to the right and y up, turned to the right by `yaw` and up by `pitch`
struct Camera
{
   double yaw, pitch, x, y, z;

   Matrix GetViewToWorld() const
   {
      const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
      return {{{cy, -sy * sp, sy * cp, x}, {0, cp, sp, y}, {-sy, -cy * sp, cy * cp, z}, {0, 0, 0, 1}}};
   }

   Matrix GetWorldToView() const
   {
      const Matrix m = GetViewToWorld();
      Matrix made = {};
      for (size_t row = 0; row < 3; row++)
      {
         for (size_t column = 0; column < 3; column++)
            made[row][column] = m[column][row];
         made[row][3] = -(m[0][row] * x + m[1][row] * y + m[2][row] * z);
      }
      made[3][3] = 1;
      return made;
   }
};

constexpr double FOCAL_X = 1.2, FOCAL_Y = 2.1, NEAR_PLANE = 0.1, FAR_DEPTH = 32264;
constexpr Matrix PROJECTION = {{{FOCAL_X, 0, 0, 0}, {0, FOCAL_Y, 0, 0}, {0, 0, 0, NEAR_PLANE}, {0, 0, 1, 0}}}; // Inverted, without an end, as in play
constexpr Matrix INVERSE_PROJECTION = {{{1 / FOCAL_X, 0, 0, 0}, {0, 1 / FOCAL_Y, 0, 0}, {0, 0, 0, 1}, {0, 0, 1 / NEAR_PLANE, 0}}};

// `far_depth`: the sky's. In play it's so far that what is near would hardly show an error in it.
void TestCameraMotion(double far_depth)
{
   const double far_device_depth = NEAR_PLANE / far_depth;
   constexpr UINT WIDTH = 96, HEIGHT = 54;
   const Camera current = {0.4, 0.1, 10, 2, -30}, previous = {0.37, 0.12, 10.5, 2.1, -30.2};
   const Matrix to_world = current.GetViewToWorld(), to_previous = Multiply(PROJECTION, previous.GetWorldToView());
   Inputs inputs = MakeInputs(WIDTH, HEIGHT);
   inputs.far_depth = float(far_depth);
   inputs.inverse_far_depth = float(1.0 / far_depth);
   const Matrix all = Multiply(to_previous, Multiply(to_world, INVERSE_PROJECTION));
   const auto set_row = [&](float (&row)[4], size_t index) {
      row[0] = float(all[index][0]);
      row[1] = float(all[index][1]);
      row[2] = float(all[index][2] * far_device_depth + all[index][3]);
      row[3] = float(all[index][2] * NEAR_PLANE); // Device depth = near / linear depth
   };
   set_row(inputs.previous_x, 0);
   set_row(inputs.previous_y, 1);
   set_row(inputs.previous_w, 3);

   std::mt19937 random(5);
   std::vector<std::array<uint8_t, 4>> texels;
   std::vector<float> depths;
   for (UINT i = 0; i < WIDTH * HEIGHT; i++)
   {
      const uint32_t bits = random();
      texels.push_back({uint8_t(bits), uint8_t(bits >> 8), uint8_t(bits >> 16), uint8_t(bits >> 24)});
      const float choices[] = {float(far_depth), float(far_depth * 1.3), INFINITY_F, float(far_depth * 0.99), 3.5f, 0.1f};
      depths.push_back(choices[random() % std::size(choices)]);
   }
   const Texture motion = CreateBytes(WIDTH, texels), depth = CreateFloat(WIDTH, depths), placeholder = CreateBytes(4, std::vector<std::array<uint8_t, 4>>(16, {255, 0, 255, 0}));

   // As the game's sky shader, 0xA197DFD1, step by step. It has the far depth, what stands nearer its own.
   const auto get_camera_motion = [&](size_t i) -> std::array<double, 2> {
      const double device_depth = NEAR_PLANE / std::min(double(depths[i]), far_depth);
      const double u = (i % WIDTH + 0.5) / WIDTH, v = (i / WIDTH + 0.5) / HEIGHT;
      std::array<double, 4> position = Transform(INVERSE_PROJECTION, {u * 2 - 1, 1 - v * 2, device_depth, 1});
      for (double& value : position)
         value /= position[3];
      position = Transform(to_previous, Transform(to_world, position));
      return {(position[0] / position[3] * 0.5 + 0.5 - u) * WIDTH, (position[1] / position[3] * -0.5 + 0.5 - v) * HEIGHT};
   };
   for (const bool has_motion_vectors : {true, false})
   {
      inputs.has_motion_vectors = has_motion_vectors;
      const InputImages made = DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, has_motion_vectors ? &motion : &placeholder, &depth, nullptr, nullptr});
      double sky_error = 0, error = 0, depth_error = 0, largest = 0, largest_near = 0;
      for (size_t i = 0; i < depths.size(); i++)
      {
         const bool is_sky = depths[i] >= far_depth;
         const auto camera = get_camera_motion(i);
         const auto uv = DecodeMotion(texels[i]);
         const double object[] = {-uv[0] * WIDTH, -uv[1] * HEIGHT};
         for (size_t axis = 0; axis < 2; axis++)
         {
            const double expected = is_sky || !has_motion_vectors ? camera[axis] : object[axis];
            double& worst = is_sky ? sky_error : error;
            worst = std::max(worst, std::abs(made.motion[i][axis] - expected) / std::max(1.0, std::abs(expected) / 100));
            double& most = is_sky ? largest : largest_near;
            most = std::max(most, std::abs(camera[axis]));
         }
         depth_error = std::max(depth_error, std::abs(made.depth[i][0] - (is_sky ? 0.0 : NEAR_PLANE / depths[i])));
      }
      const std::string name = has_motion_vectors ? "with motion vectors" : "without, a 4x4 texture in their place";
      Check(largest > 1 && sky_error < 1e-3, name + ": the sky has the camera's motion, not what is in the texture", std::format("up to {:.1f} pixels, off by {:.1e}", largest, sky_error));
      Check(largest_near > 10 * largest && error < 1e-3, name + (has_motion_vectors ? ": the rest has its own" : ": the rest has the camera's at its own depth"), std::format("the camera's up to {:.0f} pixels, off by {:.1e}", largest_near, error));
      Check(depth_error < 1e-6, name + ": the depth of all stays, the sky's is 0", std::format("off by {:.1e}", depth_error));
   }

   // The sky doesn't change by a bit, whatever the camera's way is
   const auto draw_sky = [&](float x, float y, float w) {
      const std::vector<float> sky(WIDTH * HEIGHT, float(far_depth * 1.3)); // Behind the far depth, as rounding can put it
      const Texture sky_depth = CreateFloat(WIDTH, sky);
      inputs.previous_x[3] = x, inputs.previous_y[3] = y, inputs.previous_w[3] = w;
      return DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, &motion, &sky_depth, nullptr, nullptr}).motion;
   };
   const Image still = draw_sky(0, 0, 0), far_away = draw_sky(1e6f, -3e7f, 12345.6f);
   Check(std::memcmp(still.data(), far_away.data(), still.size() * sizeof(Float4)) == 0, "the sky's motion is the same to the bit, wherever the camera went");

   // Turning to the right moves the sky to the left: it was further right
   const Matrix turned = Multiply(Multiply(PROJECTION, Camera{0, 0, 0, 0, 0}.GetWorldToView()), Multiply(Camera{0.02, 0, 0, 0, 0}.GetViewToWorld(), INVERSE_PROJECTION));
   std::ranges::copy(std::array{float(turned[0][0]), float(turned[0][1]), float(turned[0][2] * far_device_depth + turned[0][3]), 0.0f}, inputs.previous_x);
   std::ranges::copy(std::array{float(turned[1][0]), float(turned[1][1]), float(turned[1][2] * far_device_depth + turned[1][3]), 0.0f}, inputs.previous_y);
   std::ranges::copy(std::array{float(turned[3][0]), float(turned[3][1]), float(turned[3][2] * far_device_depth + turned[3][3]), 0.0f}, inputs.previous_w);
   const Image made = DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, nullptr, &depth, nullptr, nullptr}).motion;
   Check(std::ranges::all_of(made, [](const Float4& texel) { return texel[0] > 0.5f; }), "a camera that turns to the right: the sky was further right", std::format("{:.2f} pixels in the middle", made[WIDTH * (HEIGHT / 2) + WIDTH / 2][0]));
}

void TestBadMotion()
{
   constexpr UINT WIDTH = 8, HEIGHT = 4;
   std::vector<float> depths(WIDTH * HEIGHT, float(FAR_DEPTH));
   std::fill_n(depths.begin(), WIDTH, 10.0f);
   const std::array<uint8_t, 4> still = {127, 247, 255, 0};
   const Texture depth = CreateFloat(WIDTH, depths), motion = CreateBytes(WIDTH, std::vector(WIDTH * HEIGHT, still));
   bool passed = true;
   for (const float bad : {NOT_A_NUMBER, INFINITY_F, -INFINITY_F, 3e38f, 65504.0f * 100})
   {
      for (size_t at = 0; at < 9; at++)
      {
         Inputs inputs = MakeInputs(3840, 2160);
         (at < 3 ? inputs.previous_x : at < 6 ? inputs.previous_y
                                              : inputs.previous_w)[at % 3] = bad;
         for (const bool exact : {true, false})
         {
            const InputImages made = DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, &motion, &depth, nullptr, nullptr}, exact);
            passed &= IsFinite(made.motion, 2) && IsFinite(made.depth, 1);
            passed &= std::all_of(made.motion.begin(), made.motion.begin() + WIDTH, [](const Float4& texel) { return texel[0] == 0 && texel[1] == 0; });
            if (!std::isfinite(bad))
               passed &= at >= 6 || std::ranges::all_of(made.motion, [](const Float4& texel) { return texel[0] == 0 && texel[1] == 0; });
         }
      }
   }
   Check(passed, "constants of the camera that aren't numbers, or too large: finite, and 0 for the former");
   Inputs inputs = MakeInputs(3840, 2160);
   inputs.previous_w[2] = 0;
   const Image made = DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, &motion, &depth, nullptr, nullptr}, false).motion;
   Check(std::ranges::all_of(made, [](const Float4& texel) { return texel[0] == 0 && texel[1] == 0; }), "a previous position without a place: 0");
}

// ---- Depth and the reactive mask ----

void TestDepth()
{
   struct Case
   {
      const char* name;
      float far_depth;
      double nearest;
   };

   const Case cases[] = {
      {"in play", float(FAR_DEPTH), NEAR_PLANE},
      {"on the map", 4576, 500},
   };
   // That of an infinite projection, also on the map, where the game's own ends at 4576
   for (const Case& test : cases)
   {
      constexpr UINT WIDTH = 64, HEIGHT = 16;
      std::vector<float> depths;
      for (UINT i = 0; i < WIDTH * HEIGHT; i++)
         depths.push_back(float(test.nearest * std::pow(test.far_depth / test.nearest, i / double(WIDTH * HEIGHT - 9))));
      const float odd[] = {0, -1, NOT_A_NUMBER, INFINITY_F, -INFINITY_F, float(test.nearest / 2), 1e-30f, 3e38f};
      std::ranges::copy(odd, depths.end() - std::size(odd));
      Inputs inputs = MakeInputs(WIDTH, HEIGHT);
      inputs.far_depth = test.far_depth;
      inputs.near_plane = float(test.nearest);
      inputs.inverse_far_depth = 1.0f / test.far_depth;
      const Texture depth = CreateFloat(WIDTH, depths);
      const Image made = DrawInputs(WIDTH, HEIGHT, inputs, {nullptr, nullptr, &depth, nullptr, nullptr}).depth;
      double error = 0;
      bool is_valid = true;
      for (size_t i = 0; i < made.size(); i++)
      {
         is_valid &= made[i][0] >= 0 && made[i][0] <= 1 && (depths[i] < test.far_depth || std::isnan(depths[i]) || made[i][0] == 0);
         if (i < made.size() - std::size(odd))
            error = std::max(error, std::abs(made[i][0] - (depths[i] >= test.far_depth ? 0.0 : std::clamp(test.nearest / depths[i], 0.0, 1.0))));
      }
      Check(error < 1e-6, std::string("the device depth ") + test.name, std::format("off by {:.1e}", error));
      Check(is_valid, std::string("0 to 1, and 0 in the sky, ") + test.name);
   }
}

void TestReactive()
{
   constexpr UINT WIDTH = 256;
   std::vector<std::array<uint8_t, 4>> texels;
   for (UINT i = 0; i < WIDTH; i++)
      texels.push_back({uint8_t(i), 0, 0, 0});
   const Texture mask = CreateBytes(WIDTH, texels);
   Inputs inputs = MakeInputs(WIDTH, 1);
   inputs.max_reactive = 0.6f; // 153
   const Image made = DrawInputs(WIDTH, 1, inputs, {nullptr, nullptr, nullptr, &mask, nullptr}).reactive;
   bool passed = true;
   for (UINT i = 0; i < WIDTH; i++)
      passed &= std::lround(made[i][0] * 255) == long(std::min(i, 153u));
   Check(passed, "the responsive mask, up to the largest value");
   const Image none = DrawInputs(WIDTH, 1, inputs, {nullptr, nullptr, nullptr, nullptr, nullptr}).reactive;
   Check(std::ranges::all_of(none, [](const Float4& texel) { return texel[0] == 0; }), "0 without one");
}

// ---- The output ----

bool AreEqual(const Image& a, const Image& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Float4)) == 0; }

// As the game's shader, 0xA72D654C: a hash of the pixel and the seed, over 2^32
double GetNoise(uint32_t x, uint32_t y, uint32_t seed)
{
   uint32_t value = x * 0x0019660Du + y + seed;
   value = (value >> 16) ^ (value ^ 61u);
   value *= 9u;
   value = (value >> 4) ^ value;
   value *= 0x27D4EB2Du;
   value = (value >> 15) ^ value;
   return value * 2.3283064365386963e-10 - 0.5;
}

void TestEncode()
{
   constexpr UINT WIDTH = 120, HEIGHT = 70;
   constexpr float AMPLITUDE = 1.0f / 255.0f;
   std::mt19937 random(9);
   Image image;
   const float odd[] = {NOT_A_NUMBER, INFINITY_F, -INFINITY_F, -1.0f, 65504.0f, 125.0f, 0.0f, 3e38f};
   for (UINT i = 0; i < WIDTH * HEIGHT; i++)
   {
      const auto get = [&] { return float(std::pow(10.0, random() / 4294967296.0 * 5.0 - 3.0)); };
      image.push_back({get(), get(), get(), get()});
      if (i < std::size(odd))
         image.back() = {odd[i], odd[(i + 1) % std::size(odd)], odd[(i + 3) % std::size(odd)], odd[i]};
   }
   const Texture source = CreateColor(WIDTH, image);
   for (const bool is_pq : {true, false})
   {
      const std::string name = is_pq ? "PQ output" : "sRGB output";
      Encode constants = {.is_pq = float(is_pq), .seed = 1234};
      const EncodeImages plain = DrawEncode(WIDTH, HEIGHT, constants, source);
      const EncodeImages stored = DrawEncode(WIDTH, HEIGHT, constants, source, false);
      double error = 0;
      bool is_valid = IsFinite(plain.color, 4) && IsFinite(stored.color, 4);
      for (size_t i = 0; i < image.size(); i++)
      {
         for (size_t channel = 0; channel < 3; channel++)
         {
            const double linear = std::isnan(image[i][channel]) ? 0.0 : std::clamp(double(image[i][channel]), 0.0, MAX_LINEAR);
            error = std::max(error, std::abs(plain.color[i][channel] - (is_pq ? EncodePQ(linear) : EncodeSRGB(linear))));
            is_valid &= plain.color[i][channel] >= 0;
         }
      }
      Check(is_valid && error < 5e-5, name + ": finite, 0 to 10000 nits", std::format("off by {:.1e}", error));

      constants.noise = AMPLITUDE;
      const EncodeImages noisy = DrawEncode(WIDTH, HEIGHT, constants, source);
      constants.seed = 1235;
      const EncodeImages other = DrawEncode(WIDTH, HEIGHT, constants, source);
      constants = {.is_pq = float(is_pq), .noise = 1, .seed = 1234};
      const EncodeImages loud = DrawEncode(WIDTH, HEIGHT, constants, source);
      double noise_error = 0, sum = 0, largest = 0;
      for (size_t i = 0; i < image.size(); i++)
      {
         const double noise = GetNoise(uint32_t(i % WIDTH), uint32_t(i / WIDTH), 1234);
         for (size_t channel = 0; channel < 3; channel++)
         {
            const double added = double(noisy.color[i][channel]) - plain.color[i][channel];
            noise_error = std::max({noise_error, std::abs(added - noise * AMPLITUDE), std::abs(double(loud.color[i][channel]) - plain.color[i][channel] - noise)});
            largest = std::max(largest, std::abs(added));
            sum += added;
         }
      }
      const double mean = sum / double(image.size() * 3) / AMPLITUDE;
      Check(noise_error < 1e-6, name + ": the noise of the game's TAA", std::format("off by {:.1e}", noise_error));
      Check(largest < AMPLITUDE * 0.501 && largest > AMPLITUDE * 0.49 && std::abs(mean) < 0.02, name + ": half the amplitude to both sides", std::format("{:.3f}, {:.4f} on average", largest / AMPLITUDE, mean));
      Check(!AreEqual(noisy.color, other.color), name + ": another seed, other noise");
      constants.noise = -1;
      const EncodeImages negative = DrawEncode(WIDTH, HEIGHT, constants, source);
      constants.noise = NOT_A_NUMBER;
      Check(AreEqual(negative.color, plain.color) && AreEqual(DrawEncode(WIDTH, HEIGHT, constants, source).color, plain.color), name + ": none with an amplitude that isn't above 0");

      const auto is_complete = [](const EncodeImages& made) {
         return AreEqual(made.color, made.history) && std::ranges::all_of(made.color, [](const Float4& texel) { return texel[3] == 1; }) && std::ranges::all_of(made.mask, [](const Float4& texel) { return texel[0] == 0; });
      };
      Check(is_complete(plain) && is_complete(stored) && is_complete(noisy), name + ": the history is the same, alpha 1, mask 0");
   }
}

std::vector<char> ReadFile(const char* path)
{
   std::ifstream file(std::filesystem::path(path), std::ios::binary);
   return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
} // namespace

int main(int count, char** arguments)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (count != 4)
      return 1;
   CheckResult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice");
   const std::vector<char> vertex = ReadFile(arguments[1]), inputs = ReadFile(arguments[2]), encode = ReadFile(arguments[3]);
   CheckResult(device->CreateVertexShader(vertex.data(), vertex.size(), nullptr, &vertex_shader), "CreateVertexShader");
   CheckResult(device->CreatePixelShader(inputs.data(), inputs.size(), nullptr, &inputs_shader), "CreatePixelShader (inputs_ps)");
   CheckResult(device->CreatePixelShader(encode.data(), encode.size(), nullptr, &encode_shader), "CreatePixelShader (encode_ps)");
   TestTransferFunctions();
   TestBadColors();
   TestMotionVectors();
   for (const double far_depth : {FAR_DEPTH, 50.0})
   {
      std::printf("  the sky at %.0f:\n", far_depth);
      TestCameraMotion(far_depth);
   }
   TestBadMotion();
   TestDepth();
   TestReactive();
   TestEncode();
   std::printf("%d failures\n", failures);
   return failures;
}
