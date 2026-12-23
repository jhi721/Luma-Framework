#pragma once

#include <d3d11.h>

namespace Luma {
namespace Effects {
namespace RCAS {
namespace D3D11 {
// sharpness is in [0, 1]. peak is the top of the source's range, which limits the overshoot.
bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, float sharpness, float peak = 1.f);
} // namespace D3D11
} // namespace RCAS
} // namespace Effects
} // namespace Luma
