#pragma once

#include <array>
#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "Effects/SuperResolution/SRBridgeSession.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

// Shared by the D3D11 and D3D12 clients. Their `Connection` has the draws' textures in `surfaces`, and says in `refusal` and `is_lost` why one failed.
namespace Luma::Effects::SR::Bridge::D3DClient {
template <typename Resource>
constexpr bool HasDepth(size_t binding)
{
   return INPUT_BINDINGS<Resource>[binding].field == &DrawInputs<Resource>::depth_buffer;
}

inline DXGI_FORMAT GetSharedFormat(DXGI_FORMAT source, bool depth)
{
   return depth ? DXGI_FORMAT_R32_FLOAT : Utils::Format::DXGI::GetDefaultTyped(source);
}

// Releases all but those of `kept`. The draws create the others again.
template <typename Resource, typename Surface>
void ReleaseSurfaces(Surface (&surfaces)[TEXTURES], const std::array<TextureInfo, TEXTURES>& kept)
{
   for (size_t i = 0; i < TEXTURES; ++i)
   {
      const Surface& surface = surfaces[i];
      if (surface.shared && kept[i] != TextureInfo{surface.width, surface.height, uint32_t(GetSharedFormat(surface.format, HasDepth<Resource>(i)))})
         surfaces[i] = Surface();
   }
}

// Releases the textures that don't fit while the helper prepares. `get_desc`: std::expected<the API's description, Refusal>(size_t binding, Resource*)
template <typename Session, typename Resource, typename GetDesc>
std::expected<bool, Refusal> Prepare(Session& session, Type type, const SettingsData& settings, const DrawParams& params, const DrawInputs<Resource>& inputs, GetDesc&& get_desc)
{
   Preparation wanted = {.type = type, .settings = settings};
   for (size_t i = 0; i < TEXTURES; i++)
   {
      const InputBinding<Resource>& binding = INPUT_BINDINGS<Resource>[i];
      Resource* const input = inputs.*binding.field;
      if (!input || !IsRead(type, binding.key))
         continue;
      const auto desc = get_desc(i, input);
      if (!desc)
         return std::unexpected(desc.error());
      wanted.textures[i] = {uint32_t(desc->Width), desc->Height, uint32_t(GetSharedFormat(desc->Format, HasDepth<Resource>(i)))};
   }
   if (!session.IsIdle() || !session.IsConnected())
      return false;
   const std::expected<bool, std::string> ready = session.preparations.Ask(*session.connection, wanted, params, GetTickCount64());
   if (!ready)
      return std::unexpected(Refusal{ready.error(), true});
   if (!*ready)
      ReleaseSurfaces<Resource>(session.connection->surfaces, wanted.textures); // The helper needs the memory for its own textures meanwhile
   return *ready;
}

template <typename Resource, typename Session>
void ReleaseTextures(Session& session)
{
   // This runs at each present, so "has_memory" comes before the checks that call Windows
   if (!session.connection || !session.connection->has_memory || !session.IsConnected() || !session.IsIdle())
      return;
   ReleaseSurfaces<Resource>(session.connection->surfaces, {});
   session.preparations.Release(*session.connection, GetTickCount64());
}

// Of a prepared provider. `submit`: bool(Connection&), with the frame's request in the message.
template <typename State, typename Submit>
bool Evaluate(State& state, const DrawParams& params, Submit&& submit)
{
   auto& session = *state.session;
   auto& connection = *session.connection;
   Message& message = *connection.message;
   SetFrame(message, state.type, state.settings, params);
   if (!submit(connection))
   {
      state.refusal = std::move(connection.refusal);
      if (connection.is_lost)
      {
         session.DropFailed();
         if (session.attempts.HasGivenUp())
         {
            state.refusal = {std::string(GAVE_UP)};
         }
      }
      return false;
   }
   state.phases = int(message.phases);
   state.capabilities.supported = message.providers[message.provider].supported != 0;
   if (message.success != 0)
   {
      session.attempts.OnFrame();
      return true;
   }
   state.refusal = {GetFailure(state.settings), true};
   return false;
}
} // namespace Luma::Effects::SR::Bridge::D3DClient
