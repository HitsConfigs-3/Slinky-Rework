#include "modules/movement/no_fall.hpp"

#include "config/settings.hpp"
#include "events/events.hpp"
#include "gui/widgets.hpp"
#include "minecraft/mc_wrappers.hpp"

namespace slinky::modules {

namespace {

// Minimum accumulated fall distance before the ground flag is spoofed, so short hops are
// left untouched. Values below 3.0 blocks cannot cause fall damage anyway.
config::FloatSetting s_min_fall{
    {}, "Min fall distance", "%.1f", 0.5f, 0.0f, 0.5f, 20.0f, 3.0f, 3.0f
};

// Spoofs onGround = true on outgoing C03 player packets while the local player is falling,
// so the server never registers fall damage. Uses the existing C03 onGround mapping; the
// packet is still mutable in the main-thread outgoing hook (sub_18002AEE0).
void on_main_thread_packet(void* raw_event) noexcept {
    auto* ev = static_cast<events::MainThreadPacketEvent*>(raw_event);
    if (ev->packet == nullptr || ev->jni == nullptr) {
        return;
    }

    jobject c03 = minecraft::as_packet_c03_player(ev->jni, ev->packet);
    if (c03 == nullptr) {
        return;
    }

    jobject mc = minecraft::mc_get_instance(ev->jni);
    jobject player = minecraft::mc_get_player(ev->jni, mc);
    if (player == nullptr) {
        return;
    }

    if (minecraft::entity_is_on_ground(ev->jni, player)) {
        return;
    }
    if (minecraft::entity_get_fall_distance(ev->jni, player) < s_min_fall.value) {
        return;
    }

    minecraft::packet_c03_set_on_ground(ev->jni, c03, true);
}

void render_settings(gui::ClickGui* gui, gui::GuiRenderer* renderer) noexcept {
    gui::widgets::render_section_header(gui, renderer, "Main");
    s_min_fall.render(gui, renderer);
}

void visit_config(config::ConfigArchive* ar) noexcept {
    s_min_fall.visit(ar, "min_fall");
}

events::Module make_module() noexcept {
    events::Module mod{};
    mod.name = "No Fall";
    mod.description = "Prevents fall damage by spoofing ground on movement packets.";
    mod.category = events::ModuleCategory::Move;
    mod.flags = events::kModuleFlagNoHoldMode;
    mod.events[events::kEventMainThreadPacket] = {&on_main_thread_packet, 1000, 0};
    mod.render_settings = &render_settings;
    mod.visit_config = &visit_config;
    return mod;
}

events::Module s_module = make_module();

} // namespace

events::Module* get_no_fall_module() noexcept {
    return &s_module;
}

} // namespace slinky::modules
