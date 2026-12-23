#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Trace {
// The numbers the dev tools list and follow by name: the numeric settings (by their key), and what the game registered (Trace.hpp)
namespace DevValues {
struct Registered
{
   std::string name;
   bool counter = false; // Counts up, the others are values read as they are now
   double value = 0.0;
};

// Registration order, read now
std::vector<Registered> GetRegistered();
// A toggle, int or float with a value of its own. Defines and recipes compile shaders, they have their own tools.
bool IsListed(const Settings::Setting& setting);
// Presenting thread
std::optional<double> Read(std::string_view name);
} // namespace DevValues
} // namespace Trace
} // namespace Luma
#endif
