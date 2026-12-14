#include "commands/builtin_commands.hpp"

#include <cstdio>
#include <cstring>

#include "config/profile_manager.hpp"
#include "events/module.hpp"
#include "events/module_manager.hpp"
#include "minecraft/game_helpers.hpp"
#include "minecraft/mc_wrappers.hpp"
#include "modules/module_interop.hpp"
#include "modules/visual/notifications.hpp"
#include "util/keycodes.hpp"

namespace slinky::commands {

namespace {

using events::Module;
using events::ModuleManager;

char ascii_lower(char ch) noexcept {
    const auto uch = static_cast<uint8_t>(ch);
    return (static_cast<uint8_t>(uch - 'A') < 26u) ? static_cast<char>(uch + 32u) : ch;
}

// Strips separators (spaces/underscores/dashes) and lowercases into `out`.
void normalize_module_name(const char* name, size_t len, char* out, size_t out_size) noexcept {
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < out_size; ++i) {
        const char c = name[i];
        if (c == ' ' || c == '_' || c == '-') {
            continue;
        }
        out[n++] = ascii_lower(c);
    }
    out[n] = '\0';
}

// Resolves a module from a user token: exact normalized match wins, otherwise a unique
// normalized prefix match (so "!toggle aim" finds "Aim Assist").
Module* find_module_by_query(ModuleManager* mgr, const char* query, size_t query_len) noexcept {
    if (mgr == nullptr || query == nullptr) {
        return nullptr;
    }
    char needle[48]{};
    normalize_module_name(query, query_len, needle, sizeof(needle));
    const size_t needle_len = std::strlen(needle);
    if (needle_len == 0u) {
        return nullptr;
    }

    Module* prefix_match = nullptr;
    int prefix_count = 0;
    char candidate[48]{};
    for (size_t i = 0; i < mgr->module_count; ++i) {
        Module* mod = mgr->all_modules[i];
        if (mod == nullptr || mod->name == nullptr) {
            continue;
        }
        normalize_module_name(mod->name, std::strlen(mod->name), candidate, sizeof(candidate));
        if (std::strcmp(candidate, needle) == 0) {
            return mod;
        }
        if (std::strncmp(candidate, needle, needle_len) == 0) {
            prefix_match = mod;
            ++prefix_count;
        }
    }
    return (prefix_count == 1) ? prefix_match : nullptr;
}

int match_named_key(const char* token) noexcept {
    struct NamedKey {
        const char* name;
        int key_code;
    };
    static const NamedKey kNamedKeys[] = {
        {"none", input::KEY_NONE},         {"space", input::KEY_SPACE},
        {"shift", input::KEY_LSHIFT},      {"lshift", input::KEY_LSHIFT},
        {"rshift", input::KEY_RSHIFT},     {"ctrl", input::KEY_LCONTROL},
        {"lctrl", input::KEY_LCONTROL},    {"rctrl", input::KEY_RCONTROL},
        {"alt", input::KEY_LMENU},         {"lalt", input::KEY_LMENU},
        {"ralt", input::KEY_RMENU},        {"tab", input::KEY_TAB},
        {"enter", input::KEY_ENTER},       {"esc", input::KEY_ESC},
        {"backspace", input::KEY_BACKSPACE},{"del", input::KEY_DEL},
        {"ins", input::KEY_INS},           {"home", input::KEY_HOME},
        {"end", input::KEY_END},           {"up", input::KEY_UP},
        {"down", input::KEY_DOWN},         {"left", input::KEY_LEFT},
        {"right", input::KEY_RIGHT},
    };
    for (const NamedKey& entry : kNamedKeys) {
        if (std::strcmp(token, entry.name) == 0) {
            return entry.key_code;
        }
    }
    return -2; // not a named key
}

// Returns >0 for a valid Slinky keycode, 0 for "unbind", -1 for invalid.
int parse_key_token(const char* token, size_t len) noexcept {
    if (token == nullptr || len == 0u || len >= 16u) {
        return -1;
    }
    char buf[16]{};
    for (size_t i = 0; i < len; ++i) {
        buf[i] = ascii_lower(token[i]);
    }

    if (len == 1u) {
        const char c = buf[0];
        if (c >= 'a' && c <= 'z') {
            return input::KEY_A + (c - 'a');
        }
        if (c >= '0' && c <= '9') {
            return input::KEY_0 + (c - '0');
        }
    }
    if (len == 6u && std::strncmp(buf, "mouse", 5) == 0 && buf[5] >= '1' && buf[5] <= '5') {
        return input::KEY_MOUSE1 + (buf[5] - '1');
    }
    if (buf[0] == 'f' && len >= 2u) {
        int n = 0;
        bool digits = true;
        for (size_t i = 1; i < len; ++i) {
            if (buf[i] < '0' || buf[i] > '9') {
                digits = false;
                break;
            }
            n = n * 10 + (buf[i] - '0');
        }
        if (digits && n >= 1 && n <= 16) {
            return input::KEY_F1 + (n - 1);
        }
    }
    const int named = match_named_key(buf);
    if (named != -2) {
        return named;
    }
    return -1;
}

void copy_arg(char* out, size_t out_size, const CommandArgValue& arg) noexcept {
    const size_t len = (arg.str.length < out_size - 1) ? arg.str.length : out_size - 1;
    if (len > 0u && arg.str.data != nullptr) {
        std::memcpy(out, arg.str.data, len);
    }
    out[len] = '\0';
}

// sub_180053D80 (reconstructed)
void cmd_toggle(events::GameContext* ctx, const CommandArgValue* args) noexcept {
    Module* mod = find_module_by_query(ctx->module_manager, args[0].str.data, args[0].str.length);
    if (mod == nullptr) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "cNo module matches that name.");
        return;
    }
    if ((mod->flags & events::kModuleFlagNoToggleSwitch) != 0u) {
        minecraft::print_client_chat(
            ctx->jni, "\xC2\xA7" "c%s cannot be toggled.", mod->name);
        return;
    }
    const bool enable = !mod->enabled;
    ctx->module_manager->request_set_enabled(mod, enable);
    minecraft::print_client_chat(
        ctx->jni,
        "\xC2\xA7" "f%s \xC2\xA7" "7- \xC2\xA7" "%s",
        mod->name,
        enable ? "aenabled" : "cdisabled");
}

// sub_180053E30 (reconstructed)
void cmd_bind(events::GameContext* ctx, const CommandArgValue* args) noexcept {
    Module* mod = find_module_by_query(ctx->module_manager, args[0].str.data, args[0].str.length);
    if (mod == nullptr) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "cNo module matches that name.");
        return;
    }
    if ((mod->flags & events::kModuleFlagNoKeybind) != 0u) {
        minecraft::print_client_chat(
            ctx->jni, "\xC2\xA7" "c%s cannot be bound.", mod->name);
        return;
    }
    char key_token[16]{};
    copy_arg(key_token, sizeof(key_token), args[1]);
    const int key = parse_key_token(key_token, std::strlen(key_token));
    if (key < 0) {
        minecraft::print_client_chat(
            ctx->jni, "\xC2\xA7" "cUnknown key '%s'. Try a letter, F1-F12 or mouse1-5.", key_token);
        return;
    }
    ctx->module_manager->set_module_keybind(mod, static_cast<uint32_t>(key));
    if (key == 0) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "fUnbound \xC2\xA7" "o%s\xC2\xA7" "f.", mod->name);
    } else {
        minecraft::print_client_chat(
            ctx->jni,
            "\xC2\xA7" "fBound \xC2\xA7" "o%s\xC2\xA7" "f to \xC2\xA7" "o%s\xC2\xA7" "f.",
            mod->name,
            input::get_key_name(key));
    }
}

void cmd_config_load(events::GameContext* ctx, const CommandArgValue* args) noexcept {
    char name[64]{};
    copy_arg(name, sizeof(name), args[0]);
    // Empty name means "reset to defaults" (load_or_reset_profile takes nullptr for that).
    const char* profile = (name[0] != '\0') ? name : nullptr;
    const int err = config::load_or_reset_profile(profile, ctx->module_manager);
    if (err == 0) {
        if (profile != nullptr) {
            minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "aLoaded profile \xC2\xA7" "o%s\xC2\xA7" "a.", profile);
        } else {
            minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "aReset to default settings.");
        }
    } else {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "cCould not load profile (error %d).", err);
    }
}

void cmd_config_save(events::GameContext* ctx, const CommandArgValue* args) noexcept {
    char name[64]{};
    copy_arg(name, sizeof(name), args[0]);
    const int err = config::save_profile(name, true, ctx->module_manager);
    if (err == 0) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "aSaved profile \xC2\xA7" "o%s\xC2\xA7" "a.", name);
    } else {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "cCould not save profile (error %d).", err);
    }
}

void cmd_config_list(events::GameContext* ctx, const CommandArgValue* /*args*/) noexcept {
    if (ctx->profile_registry == nullptr) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "cNo profiles found.");
        return;
    }
    size_t count = 0;
    const config::ProfileEntry* entries = ctx->profile_registry->get_entries(&count);
    const char* active = config::get_active_profile_name();
    minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "7Profiles (%zu):", count);
    if (count == 0u || entries == nullptr) {
        minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "f  (none)");
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        const bool is_active = (active != nullptr) && (std::strcmp(entries[i].name, active) == 0);
        minecraft::print_client_chat(
            ctx->jni,
            "\xC2\xA7" "f  %s%s",
            entries[i].name,
            is_active ? " \xC2\xA7" "a(active)" : "");
    }
}

// sub_180053E90 (reconstructed)
void cmd_panic(events::GameContext* ctx, const CommandArgValue* /*args*/) noexcept {
    ModuleManager* mgr = ctx->module_manager;
    if (mgr == nullptr) {
        return;
    }
    Module* gui_mod = modules::get_gui_module();
    Module* notif_mod = modules::get_notifications_module();
    size_t disabled = 0;
    for (size_t i = 0; i < mgr->module_count; ++i) {
        Module* mod = mgr->all_modules[i];
        if (mod == nullptr || mod == gui_mod || mod == notif_mod) {
            continue;
        }
        if ((mod->flags & events::kModuleFlagNoToggleSwitch) != 0u) {
            continue;
        }
        if (mod->enabled) {
            mgr->request_set_enabled(mod, false);
            ++disabled;
        }
    }
    minecraft::print_client_chat(
        ctx->jni, "\xC2\xA7" "aPanic: disabled %zu module%s.", disabled, (disabled == 1u) ? "" : "s");
}

void cmd_help(events::GameContext* ctx, const CommandArgValue* /*args*/) noexcept {
    minecraft::print_client_chat(ctx->jni, "\xC2\xA7" "7Slinky commands:");
    for (const CommandSpec* it = root_commands(); it != nullptr && it->name != nullptr; ++it) {
        minecraft::print_client_chat(
            ctx->jni,
            "\xC2\xA7" "f  !%s \xC2\xA7" "7- %s",
            it->name,
            (it->description != nullptr) ? it->description : "");
    }
    minecraft::print_client_chat(
        ctx->jni, "\xC2\xA7" "f  !!<message> \xC2\xA7" "7- Send \xC2\xA7" "o!message \xC2\xA7" "7in chat");
}

const CommandSpec s_config_subcommands[] = {
    {
        "load",
        "Load a profile (omit name to reset to defaults)",
        {
            {"name", CommandArgType::String, kCommandArgOptional, {}},
            {},
            {},
        },
        cmd_config_load,
        nullptr,
    },
    {
        "save",
        "Save the current settings as a profile",
        {
            {"name", CommandArgType::String, kCommandArgRequired, {}},
            {},
            {},
        },
        cmd_config_save,
        nullptr,
    },
    {
        "list",
        "List saved profiles",
        {},
        cmd_config_list,
        nullptr,
    },
    {},
};

const CommandSpec s_builtin_commands[] = {
    {
        "toggle",
        "Enable or disable a module",
        {
            {"module", CommandArgType::String, kCommandArgRequired, {}},
            {},
            {},
        },
        cmd_toggle,
        nullptr,
    },
    {
        "bind",
        "Bind a module to a key",
        {
            {"module", CommandArgType::String, kCommandArgRequired, {}},
            {"key", CommandArgType::String, kCommandArgRequired, {}},
            {},
        },
        cmd_bind,
        nullptr,
    },
    {
        "config",
        "Manage profiles",
        {},
        nullptr,
        s_config_subcommands,
    },
    {
        "panic",
        "Disable every module",
        {},
        cmd_panic,
        nullptr,
    },
    {
        "help",
        "List available commands",
        {},
        cmd_help,
        nullptr,
    },
    {},
};

} // namespace

const CommandSpec* get_builtin_commands() noexcept {
    return s_builtin_commands;
}

} // namespace slinky::commands
