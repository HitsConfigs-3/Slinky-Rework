#pragma once
#include "events/module.hpp"

namespace slinky::gui {
struct ClickGui;
struct GuiRenderer;
} // namespace slinky::gui

namespace slinky::modules {
events::Module* get_gui_module() noexcept;
void gui_render_graphics_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
void gui_render_appearance_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept;
} // namespace slinky::modules
