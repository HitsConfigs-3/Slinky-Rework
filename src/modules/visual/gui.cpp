#include "modules/visual/gui.hpp"

#include "nanovg.h"

#include "commands/command_manager.hpp"
#include "config/profile_manager.hpp"
#include "config/settings.hpp"
#include "gui/click_gui.hpp"
#include "gui/gui_internal.hpp"
#include "gui/widgets.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "util/keycodes.hpp"
#include "util/time.hpp"

namespace slinky::modules {

namespace {

constexpr float kScaleFactors[4] = {0.75f, 1.0f, 1.5f, 2.0f};

constexpr const char* kScaleOptions[4] = {
    "Small (75%)",
    "Medium (100%)",
    "Large (150%)",
    "Extra large (200%)",
};

constexpr const char* kThemeOptions[4] = {
    "Slinky",
    "Ocean",
    "Mono",
    "Custom",
};

// Preset accent colors for the named themes; index matches kThemeOptions. "Custom"
// (index 3) uses s_accent_color instead.
constexpr math::Color3f kThemeAccents[3] = {
    {0.953f, 0.365f, 0.071f}, // Slinky orange
    {0.216f, 0.545f, 0.937f}, // Ocean blue
    {0.859f, 0.859f, 0.859f}, // Mono white
};

config::ModeSetting s_theme{
    {}, "Theme", 4, 0, kThemeOptions, 0, 0, false
};

config::ModeSetting s_scale{
    {}, "Scale", 4, 0, kScaleOptions, 1, 0, false
};

config::ColorSetting s_accent_color{
    "Accent color", {0.953f, 0.365f, 0.071f}, {0.0f, 0.0f, 0.0f}
};

config::BoolSetting s_allow_input{{}, "Allow input while open", true, false};
config::BoolSetting s_compact{{}, "Compact", false, false};
config::BoolSetting s_wide{{}, "Wide", false, false};

config::FloatSetting s_panel_opacity{
    {}, "Panel opacity", "%.2f", 0.05f, 0.0f, 0.20f, 1.00f, 1.00f, 1.00f
};
config::FloatSetting s_corner_radius{
    {}, "Corner radius", "%.0f px", 1.0f, 0.0f, 0.0f, 32.0f, 20.0f, 20.0f
};
config::FloatSetting s_animation_speed{
    {}, "Animation speed", "%.2fx", 0.05f, 0.0f, 0.25f, 3.00f, 1.00f, 1.00f
};
config::BoolSetting s_reduce_motion{{}, "Reduce motion", false, false};
config::BoolSetting s_low_end{{}, "Low-end mode", false, false};

constexpr const char* kPanelStyleOptions[3] = {
    "Solid",
    "Spotlight",
    "Liquid Glass",
};
config::ModeSetting s_panel_style{
    {}, "Style", 3, 0, kPanelStyleOptions, 0, 0, false
};
config::FloatSetting s_glow{
    {}, "Glow strength", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.80f, 0.80f
};
config::FloatSetting s_spotlight{
    {}, "Spotlight strength", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.5f, 0.5f
};
config::FloatSetting s_frost{
    {}, "Opacity", "%.2f", 0.05f, 0.0f, 0.20f, 0.95f, 0.70f, 0.70f
};
config::BoolSetting s_glass_rim{{}, "Rim highlight", true, false};

// Liquid Glass tuning (Customizer > Styles > Liquid Glass). Values are clamped by the
// renderer (gui_renderer.cpp) before use.
config::FloatSetting s_glass_tint{
    {}, "Glass tint", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.26f, 0.26f
};
config::FloatSetting s_glass_refraction{
    {}, "Edge refraction", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.45f, 0.45f
};
config::FloatSetting s_glass_rim_glow{
    {}, "Rim glow", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.70f, 0.70f
};
config::FloatSetting s_glass_dispersion{
    {}, "Dispersion", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.18f, 0.18f
};
config::BoolSetting s_glass_highlight{{}, "Top highlight", true, false};

config::FloatSetting s_blur_intensity{
    {}, "Blur intensity", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.70f, 0.70f
};
config::FloatSetting s_blur_clarity{
    {}, "Blur clarity", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.50f, 0.50f
};

config::BoolSetting s_widget_blur{{}, "Blur widgets", true, false};

config::BoolSetting s_background_blur{{}, "Background blur", false, false};
config::FloatSetting s_background_blur_strength{
    {}, "Background darkness", "%.2f", 0.05f, 0.0f, 0.0f, 1.0f, 0.55f, 0.55f
};

gui::ClickGui s_click_gui{};
bool s_unloading = false;
// Debounce deadline for the global-settings autosave (-1 = nothing pending).
double s_global_save_due = -1.0;

// Compact segmented control for a small ModeSetting (used for the panel Style) so the active
// option is obvious, instead of the collapsed dropdown. Writes straight into `*value` and
// marks the profile dirty so the autosave persists it (AGENTS.md §5.6).
void render_segmented_control(
    gui::ClickGui* gui,
    gui::GuiRenderer* renderer,
    const char* const* options,
    int count,
    int* value) noexcept
{
    if (gui == nullptr || renderer == nullptr || options == nullptr || value == nullptr ||
        count <= 0) {
        return;
    }
    NVGcontext* vg = renderer->vg;
    const math::Vec4f row = gui->next_cell(34.0f);
    gui::detail::fill_widget_bg(renderer, row, 8.0f, false);

    const float seg_w = row.w / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const math::Vec4f seg = math::make_rect(
            row.x + seg_w * static_cast<float>(i) + 3.0f,
            row.y + 3.0f,
            seg_w - 6.0f,
            row.h - 6.0f);
        const bool selected = (*value == i);
        if (selected) {
            NVGcolor acc = gui->accent_color;
            acc.a = 0.40f;
            nvgFillColor(vg, acc);
            renderer->fill_rounded_rect(seg, 6.0f);
        } else if (gui->is_hovered(seg)) {
            nvgFillColor(vg, gui::detail::color_widget_hover());
            renderer->fill_rounded_rect(seg, 6.0f);
        }
        nvgFontSize(vg, 14.0f);
        nvgFillColor(vg, selected ? gui::detail::color_text_hover()
                                  : gui::detail::color_text_muted());
        renderer->draw_text(seg, gui::kTextAlignCenterMiddle, gui::kFontRegular, options[i]);
        if (!selected && gui->consume_click_in(seg)) {
            *value = i;
            config::mark_profile_dirty(true);
        }
    }
}

// Matches sub_180053D20
void on_game_tick(void* raw_event) noexcept {
    events::GameContext* ctx = static_cast<events::ContextEvent*>(raw_event)->ctx;
    if (minecraft::lwjgl_mouse_is_grabbed(ctx->jni)) {
        minecraft::lwjgl_mouse_set_grabbed(ctx->jni, false);
    }
}

// Matches sub_180053D60
void on_module_state_changed(void* raw_event) noexcept {
    const auto* ev = static_cast<const events::ModuleStateChangedEvent*>(raw_event);
    if (ev->module != get_gui_module()) {
        return;
    }

    events::GameContext* ctx = ev->ctx;
    if (ev->enabled) {
        if (minecraft::lwjgl_mouse_is_grabbed(ctx->jni)) {
            const int32_t disp_w = minecraft::lwjgl_display_get_width(ctx->jni);
            const int32_t disp_h = minecraft::lwjgl_display_get_height(ctx->jni);
            minecraft::lwjgl_mouse_set_cursor_position(ctx->jni, disp_w / 2, disp_h / 2);
            minecraft::lwjgl_mouse_set_grabbed(ctx->jni, false);
        }
        s_click_gui.on_open(time::now_seconds());
    } else {
        if (minecraft::mc_has_ingame_focus(ctx->jni, ctx->minecraft)) {
            minecraft::lwjgl_mouse_set_grabbed(ctx->jni, true);
        }
        s_click_gui.close_modal(time::now_seconds());
        s_click_gui.reset_interaction();
        if (!s_unloading) {
            const int err = config::save_global_settings(ctx->module_manager, ctx->profile_registry);
            if (err != 0) {
                events::ErrorNotificationEvent err_ev{};
                err_ev.id = events::kEventErrorNotification;
                err_ev.error_code = err;
                ctx->module_manager->dispatch(&err_ev);
            }
        }
    }
}

// Matches sub_180053E90
void on_gui_frame_poll(void* raw_event) noexcept {
    auto* ev = static_cast<events::GuiFramePollEvent*>(raw_event);
    ev->render_flags |= 3u;
}

// Matches sub_180053EA0
void on_gui_render_2d(void* raw_event) noexcept {
    auto* ev = static_cast<events::GuiRender2DEvent*>(raw_event);
    events::GameContext* ctx = ev->ctx;

    const math::Color3f accent = gui_get_accent_color();
    s_click_gui.accent_color = nvgRGBf(accent.r, accent.g, accent.b);
    s_click_gui.hide_descriptions = s_compact.value;
    s_click_gui.wide_layout = s_wide.value;

    gui::detail::set_panel_opacity(s_panel_opacity.value);
    gui::detail::set_corner_radius(s_corner_radius.value);
    gui::detail::set_animation(s_animation_speed.value,
                               s_reduce_motion.value || s_low_end.value);
    gui::detail::set_panel_style(s_panel_style.value, s_glow.value, s_spotlight.value,
                                 s_frost.value, s_glass_rim.value);
    gui::detail::set_liquid_glass(
        s_glass_refraction.value,
        s_glass_rim_glow.value,
        s_glass_tint.value,
        s_glass_highlight.value,
        s_glass_dispersion.value,
        accent.r,
        accent.g,
        accent.b);
    gui::detail::set_cursor(s_click_gui.cursor_fb.x / ev->renderer->scale,
                            s_click_gui.cursor_fb.y / ev->renderer->scale);
    gui::detail::set_blur(s_panel_style.value != 0, s_blur_intensity.value, s_blur_clarity.value);
    gui::detail::set_blur_background(s_background_blur.value, s_background_blur_strength.value);
    gui::detail::set_widget_blur(s_widget_blur.value);

    s_click_gui.render(ev->renderer, ctx->module_manager, ctx->profile_registry);

    // Debounced autosave of the global settings (.slinky/settings). Any setting edit calls
    // mark_profile_dirty(true), which also raises the global-dirty flag; we write ~1 s after
    // the last change so Customizer edits survive an exit that never closes the GUI.
    const double now = time::now_seconds();
    if (config::is_global_dirty()) {
        if (s_global_save_due < 0.0) {
            s_global_save_due = now + 1.0;
        } else if (now >= s_global_save_due) {
            if (config::save_global_settings(ctx->module_manager, ctx->profile_registry) == 0) {
                config::mark_global_dirty(false);
            }
            s_global_save_due = -1.0;
        }
    } else {
        s_global_save_due = -1.0;
    }
}

// Matches sub_180053F20
void on_client_shutdown(void* raw_event) noexcept {
    (void)raw_event;
    s_unloading = true;
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_allow_input.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_theme.visit(ar, "theme");
    s_scale.visit(ar, "scale");
    s_accent_color.visit(ar, "accent_color");
    s_allow_input.visit(ar, "allow_input");
    s_compact.visit(ar, "compact");
    s_wide.visit(ar, "wide");
    s_panel_opacity.visit(ar, "panel_opacity");
    s_corner_radius.visit(ar, "corner_radius");
    s_animation_speed.visit(ar, "animation_speed");
    s_reduce_motion.visit(ar, "reduce_motion");
    s_low_end.visit(ar, "low_end");
    s_panel_style.visit(ar, "panel_style");
    s_glow.visit(ar, "glow_strength");
    s_spotlight.visit(ar, "spotlight_strength");
    s_frost.visit(ar, "frost_opacity");
    s_glass_rim.visit(ar, "glass_rim");
    s_glass_highlight.visit(ar, "glass_highlight");
    s_glass_tint.visit(ar, "glass_tint");
    s_glass_refraction.visit(ar, "glass_refraction");
    s_glass_rim_glow.visit(ar, "glass_rim_glow");
    s_glass_dispersion.visit(ar, "glass_dispersion");
    s_blur_intensity.visit(ar, "blur_intensity");
    s_blur_clarity.visit(ar, "blur_clarity");
    s_background_blur.visit(ar, "background_blur");
    s_background_blur_strength.visit(ar, "background_blur_strength");
    s_widget_blur.visit(ar, "widget_blur");
}

events::Module create_module() noexcept {
    events::Module mod{};
    mod.name = "GUI";
    mod.description = "Graphical interface for the cheat.";
    mod.category = events::ModuleCategory::Visual;
    mod.flags = events::kModuleFlagNoToggleSwitch |
                events::kModuleFlagHiddenFromHud |
                events::kModuleFlagNoHoldMode |
                events::kModuleFlagGlobalSettings;
    mod.keybind = input::KEY_RSHIFT;
    mod.events[events::kEventGameTick] = {&on_game_tick, 0};
    mod.events[events::kEventModuleStateChanged] = {&on_module_state_changed, 0};
    mod.events[events::kEventGuiFramePoll] = {&on_gui_frame_poll, 0};
    mod.events[events::kEventGuiRender2D] = {&on_gui_render_2d, 0};
    mod.events[events::kEventClientShutdown] = {&on_client_shutdown, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

} // namespace

void gui_initialize_click_gui() noexcept {
    s_click_gui.initialize();
}

// Matches sub_180053BD0
bool gui_is_unload_confirmed() noexcept {
    return s_click_gui.is_unload_requested();
}

// Matches sub_180053BF0
float gui_get_scale_factor() noexcept {
    const int32_t idx = s_scale.value;
    if (idx >= 0 && idx < 4) {
        return kScaleFactors[idx];
    }
    return 1.0f;
}

// Matches sub_180053C10
math::Color3f gui_get_accent_color() noexcept {
    const int32_t theme = s_theme.value;
    if (theme >= 0 && theme < 3) {
        return kThemeAccents[theme];
    }
    return s_accent_color.value;
}

// Renders the appearance settings that the Customizer's Graphics card hosts (theme,
// layout). Lives here so the settings keep a single source of truth and persist under
// the GUI module's global settings.
void gui_render_graphics_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Theme");
    s_theme.render(gui, renderer);
    if (s_theme.value == 3) {
        s_accent_color.render(gui, renderer);
    }
    gui::widgets::render_section_header(gui, renderer, "Layout");
    s_scale.render(gui, renderer);
    s_compact.render(gui, renderer);
    s_wide.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Panel");
    s_panel_opacity.render(gui, renderer);
    s_corner_radius.render(gui, renderer);
    gui::widgets::render_section_header(gui, renderer, "Background");
    s_background_blur.render(gui, renderer);
    if (s_background_blur.value) {
        s_background_blur_strength.render(gui, renderer);
    }
    gui::widgets::render_section_header(gui, renderer, "Motion");
    s_animation_speed.render(gui, renderer);
    s_reduce_motion.render(gui, renderer);
    s_low_end.render(gui, renderer);
}

// Appearance card: how cards and tabs are drawn. The sub-settings change with the style.
void gui_render_appearance_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Panel style");
    render_segmented_control(gui, renderer, kPanelStyleOptions, 3, &s_panel_style.value);
    switch (s_panel_style.value) {
        case 1: // Spotlight (blur + dark glow + cursor spotlight)
            s_blur_intensity.render(gui, renderer);
            s_blur_clarity.render(gui, renderer);
            s_frost.render(gui, renderer);
            s_glow.render(gui, renderer);
            s_spotlight.render(gui, renderer);
            s_glass_rim.render(gui, renderer);
            break;
        case 2: // Liquid Glass (blurred backdrop + lens refraction + angular rim)
            s_blur_intensity.render(gui, renderer);
            s_blur_clarity.render(gui, renderer);
            s_frost.render(gui, renderer);
            s_glass_tint.render(gui, renderer);
            s_glass_refraction.render(gui, renderer);
            s_glass_rim_glow.render(gui, renderer);
            s_glass_dispersion.render(gui, renderer);
            s_glass_rim.render(gui, renderer);
            s_glass_highlight.render(gui, renderer);
            s_glow.render(gui, renderer);
            break;
        default: // Solid
            break;
    }
    gui::widgets::render_section_header(gui, renderer, "Widgets");
    s_widget_blur.render(gui, renderer);
}

// Matches sub_180053C30
bool gui_handle_window_input(
    const input::InputEvent* event,
    bool was_already_down,
    events::ModuleManager* manager) noexcept
{
    events::Module* gui_mod = get_gui_module();
    if (gui_mod->enabled && s_click_gui.handle_input(event, time::now_seconds())) {
        return true;
    }

    if (event->kind == input::InputEventKind::KeyOrButton && event->pressed == 1) {
        const int32_t key_code = event->key.key_code;
        if (key_code != 0) {
            if (!was_already_down && key_code == gui_mod->keybind) {
                manager->request_set_enabled(gui_mod, !gui_mod->enabled);
                return true;
            }
            if (gui_mod->enabled && key_code == input::KEY_ESC) {
                manager->request_set_enabled(gui_mod, false);
                return true;
            }
        }
    }

    return gui_mod->enabled &&
           (event->kind != input::InputEventKind::KeyOrButton ||
            !s_allow_input.value ||
            static_cast<uint32_t>(event->key.key_code) <= static_cast<uint32_t>(input::KEY_MOUSE5));
}

// Matches sub_180053CF0
void gui_command_open(events::GameContext* ctx, const commands::CommandArgValue* args) noexcept {
    (void)args;
    ctx->module_manager->request_set_enabled(get_gui_module(), true);
}

// Matches off_18016DAC8
const commands::CommandSpec& get_gui_command_spec() noexcept {
    static constexpr commands::CommandSpec kGuiCommandSpec{
        "gui",
        "Opens the GUI",
        {},
        &gui_command_open,
        nullptr,
    };
    return kGuiCommandSpec;
}

events::Module* get_gui_module() noexcept {
    static events::Module s_module = create_module();
    return &s_module;
}

} // namespace slinky::modules
