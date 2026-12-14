#pragma once

#include "commands/command_manager.hpp"

namespace slinky::commands {

// Null-terminated array of the extra root commands added on top of the two module-owned
// roots (`!f`, `!gui`): toggle, bind, config, panic, help. Passed to initialize_commands.
const CommandSpec* get_builtin_commands() noexcept;

} // namespace slinky::commands
