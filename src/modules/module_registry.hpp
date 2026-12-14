#pragma once

#include <cstddef>
#include "events/module.hpp"

namespace slinky::modules {

// 67 reconstructed modules (off_18016BC90) + 1 added (No Fall) = 68.
inline constexpr size_t kModuleRegistryCount = 68;

// Returns the module registry. Entries [0..66] mirror off_18016BC90; [67] is the added
// No Fall module.
events::Module* const* get_module_registry() noexcept;

} // namespace slinky::modules
