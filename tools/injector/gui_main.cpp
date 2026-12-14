/**
 * Slinky Rework - splash loader for libslinky.dll.
 *
 * A small, rounded, dark window. The Slinky logo rests centered for two seconds,
 * then slides up with an ease-out and reveals a thin progress bar painted with the
 * logo's own gradient plus the caption "Inyectando dll..". The loader finds the
 * Minecraft JVM by itself and injects; a soft chime marks the result. No console,
 * no arguments, no process list to read.
 *
 * Rendering: a per-pixel-alpha layered window. Everything is drawn with GDI+ into
 * a premultiplied 32-bit DIB and presented with UpdateLayeredWindow, which is what
 * gives the antialiased rounded corners. The logo is embedded as an RCDATA resource
 * and the executable icon as an ICON resource (see injector_gui.rc); libslinky.dll
 * itself is embedded as RCDATA resource 102 (see the generated slinky_payload.rc)
 * and written to %LOCALAPPDATA% at startup. The loader is one self-contained file.
 *
 * Build:  cmake --build build --target slinky_injector_gui
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h> // CreateStreamOnHGlobal (WIN32_LEAN_AND_MEAN hides it)

#include <algorithm>
using std::max;
using std::min;

#include <gdiplus.h>
#include <mmsystem.h>

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "injector_core.hpp"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

using namespace Gdiplus;

constexpr wchar_t kWindowClass[] = L"OpenSlinkySplash";
constexpr wchar_t kWindowTitle[] = L"OpenSlinky Injector";

constexpr UINT kMsgInjectDone = WM_APP + 1;
constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT kFrameIntervalMs = 16;
constexpr int kLogoSrcId = 101;
constexpr int kPayloadSrcId = 102;

// Timeline, milliseconds.
constexpr ULONGLONG kHoldMs = 2000;         // logo alone, centered
constexpr ULONGLONG kMoveMs = 650;          // logo slides up, bar and caption fade in
constexpr ULONGLONG kDoneCloseMs = 1800;    // auto-close after a successful inject
constexpr ULONGLONG kSearchTimeoutMs = 60000;
constexpr ULONGLONG kSearchRetryMs = 700;

// Layout, device-independent pixels at 96 dpi.
constexpr float kWindowW = 400.0f;
constexpr float kWindowH = 240.0f;
constexpr float kCorner = 16.0f;
constexpr float kLogoH = 132.0f;
constexpr float kLogoYMoved = 24.0f;
constexpr float kBarW = 200.0f;
constexpr float kBarH = 6.0f;
constexpr float kBarY = 176.0f;
constexpr float kCaptionY = 190.0f;
constexpr float kCaptionH = 26.0f;
constexpr float kCaptionSize = 15.0f;

const Color kPanel(255, 26, 26, 26);
const Color kBorder(255, 62, 62, 62);
const Color kTrack(255, 46, 46, 46);
const Color kText(255, 226, 226, 226);
const Color kTextError(255, 244, 118, 118);

enum class Phase { Hold, Move, Search, Injecting, Done, Failed };

// --- state -----------------------------------------------------------------

HWND g_window = nullptr;
float g_scale = 1.0f;
int g_width = 0;
int g_height = 0;

HDC g_mem_dc = nullptr;
HBITMAP g_dib = nullptr;
void* g_bits = nullptr;
Bitmap* g_canvas = nullptr;
Graphics* g_gfx = nullptr;
Bitmap* g_logo = nullptr;
Font* g_font_caption = nullptr;
ULONG_PTR g_gdi_token = 0;

ULONGLONG g_start = 0;
Phase g_phase = Phase::Hold;
ULONGLONG g_phase_start = 0;
ULONGLONG g_inject_start = 0;
ULONGLONG g_inject_done_tick = 0;
float g_progress_at_done = 0.0f;
bool g_inject_done = false;
ULONGLONG g_last_search = 0;
std::wstring g_result_text;
std::wstring g_keybind_name = L"Right Shift";

std::wstring g_dll_path;
std::vector<BYTE> g_sound_ok;
std::vector<BYTE> g_sound_error;

float scale(float dip) {
    return dip * g_scale;
}

int pixels(float dip) {
    return static_cast<int>(std::lround(dip * g_scale));
}

void play(const std::vector<BYTE>& wav) {
    if (wav.empty()) {
        return;
    }
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
               SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

// --- sound -----------------------------------------------------------------

struct ChimeNote {
    double start_ms;
    double freq;
};

// A soft bell, built as 16-bit mono PCM in memory. The loader ships no audio file;
// PlaySound(SND_MEMORY) plays straight from the buffer, which stays alive for the
// whole process. This plays right after loading a DLL into the player's game, so it
// is deliberately gentle and clean: a near-pure sine with only a touch of second
// harmonic, a raised-cosine attack so the onset has no click, a slow exponential
// tail, and a short fade-out at the very end (without it the note is cut mid-decay,
// which clicks). A one-pole low pass shaves off any remaining edge.
std::vector<BYTE> build_chime(const ChimeNote* notes, size_t count, double note_ms,
                              double level) {
    const int rate = 44100;
    const size_t span = static_cast<size_t>(note_ms * rate / 1000.0);
    const size_t attack_len = static_cast<size_t>(0.022 * rate);   // 22 ms
    const size_t release_len = static_cast<size_t>(0.070 * rate);  // 70 ms

    size_t last_start = 0;
    for (size_t n = 0; n < count; ++n) {
        last_start =
            std::max(last_start, static_cast<size_t>(notes[n].start_ms * rate / 1000.0));
    }
    const size_t total = last_start + span + 1;

    std::vector<double> mix(total, 0.0);
    for (size_t n = 0; n < count; ++n) {
        const size_t start = static_cast<size_t>(notes[n].start_ms * rate / 1000.0);
        const double freq = notes[n].freq;
        for (size_t i = 0; i < span && start + i < total; ++i) {
            const double t = static_cast<double>(i) / rate;
            double attack = 1.0;
            if (i < attack_len) {
                attack = 0.5 - 0.5 * std::cos(M_PI * static_cast<double>(i) / attack_len);
            }
            double release = 1.0;
            if (span > release_len && i >= span - release_len) {
                const double u = static_cast<double>(span - i) / release_len;
                release = 0.5 - 0.5 * std::cos(M_PI * u);
            }
            const double decay = std::exp(-t * 3.0);
            const double w = 2.0 * M_PI * freq * t;
            const double voice =
                std::sin(w) + 0.06 * std::sin(2.0 * w) + 0.015 * std::sin(3.0 * w);
            mix[start + i] += voice * attack * release * decay;
        }
    }

    double peak = 0.0;
    for (double value : mix) {
        peak = std::max(peak, std::fabs(value));
    }
    const double gain = peak > 0.0 ? level / peak : 0.0;

    double filtered = 0.0;
    std::vector<short> pcm(total);
    for (size_t i = 0; i < total; ++i) {
        filtered += 0.30 * (mix[i] - filtered);
        const double v = std::max(-1.0, std::min(1.0, filtered * gain));
        pcm[i] = static_cast<short>(v * 32767.0);
    }

    const DWORD data_bytes = static_cast<DWORD>(pcm.size() * sizeof(short));
    std::vector<BYTE> wav(static_cast<size_t>(44) + data_bytes);
    BYTE* p = wav.data();

    auto put32 = [](BYTE* d, DWORD v) {
        d[0] = static_cast<BYTE>(v & 0xff);
        d[1] = static_cast<BYTE>((v >> 8) & 0xff);
        d[2] = static_cast<BYTE>((v >> 16) & 0xff);
        d[3] = static_cast<BYTE>((v >> 24) & 0xff);
    };
    auto put16 = [](BYTE* d, WORD v) {
        d[0] = static_cast<BYTE>(v & 0xff);
        d[1] = static_cast<BYTE>((v >> 8) & 0xff);
    };

    std::memcpy(p, "RIFF", 4);
    put32(p + 4, 36 + data_bytes);
    std::memcpy(p + 8, "WAVE", 4);
    std::memcpy(p + 12, "fmt ", 4);
    put32(p + 16, 16);
    put16(p + 20, 1);                          // PCM
    put16(p + 22, 1);                          // mono
    put32(p + 24, static_cast<DWORD>(rate));
    put32(p + 28, static_cast<DWORD>(rate * 2));
    put16(p + 32, 2);                          // block align
    put16(p + 34, 16);                         // bits per sample
    std::memcpy(p + 36, "data", 4);
    put32(p + 40, data_bytes);
    std::memcpy(p + 44, pcm.data(), data_bytes);
    return wav;
}

// --- drawing helpers -------------------------------------------------------

std::wstring user_settings_path() {
    wchar_t profile[MAX_PATH] = {};
    const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", profile,
                                              static_cast<DWORD>(_countof(profile)));
    if (len == 0 || len >= _countof(profile)) {
        return std::wstring();
    }
    return std::wstring(profile) + L"\\.slinky\\settings";
}

bool read_file_bytes(const std::wstring& path, std::string& out) {
    if (path.empty()) {
        return false;
    }
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    if (!file) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

// The GUI module is serialized as {"GUI":{...,"__bind":<keycode>,...}} in
// .slinky/settings. Pull just that one number out; a full JSON parse is not worth a
// dependency inside the loader.
int gui_keybind_from_settings() {
    std::string json;
    if (!read_file_bytes(user_settings_path(), json)) {
        return 0;
    }

    const size_t gui = json.find("\"GUI\"");
    const size_t open = gui == std::string::npos ? std::string::npos : json.find('{', gui);
    if (open == std::string::npos) {
        return 0;
    }

    // Walk braces (skipping strings) to isolate the GUI object.
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    size_t close = std::string::npos;
    for (size_t i = open; i < json.size(); ++i) {
        const char c = json[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                close = i;
                break;
            }
        }
    }
    if (close == std::string::npos) {
        return 0;
    }

    const std::string object = json.substr(open, close - open + 1);
    const size_t bind = object.find("\"__bind\"");
    size_t i = bind == std::string::npos ? std::string::npos : object.find(':', bind);
    if (i == std::string::npos) {
        return 0;
    }
    while (++i < object.size() && std::isdigit(static_cast<unsigned char>(object[i])) == 0) {
    }
    if (i >= object.size()) {
        return 0;
    }
    const int code = std::atoi(object.c_str() + i);
    return code >= 1 && code <= 103 ? code : 0;
}

// Readable names for the Slinky keycodes (src/util/keycodes.hpp), indexed by code.
const wchar_t* key_display_name(int code) {
    static const wchar_t* names[104] = {
        L"None",
        L"Mouse 1", L"Mouse 2", L"Mouse 3", L"Mouse 4", L"Mouse 5",
        L"0", L"1", L"2", L"3", L"4", L"5", L"6", L"7", L"8", L"9",
        L"Numpad 0", L"Numpad 1", L"Numpad 2", L"Numpad 3", L"Numpad 4",
        L"Numpad 5", L"Numpad 6", L"Numpad 7", L"Numpad 8", L"Numpad 9",
        L"A", L"B", L"C", L"D", L"E", L"F", L"G", L"H", L"I", L"J",
        L"K", L"L", L"M", L"N", L"O", L"P", L"Q", L"R", L"S", L"T",
        L"U", L"V", L"W", L"X", L"Y", L"Z",
        L":", L"+", L",", L"-", L".", L"/", L"`", L"[", L"\\", L"]", L"'",
        L"Left Arrow", L"Up Arrow", L"Right Arrow", L"Down Arrow",
        L"F1", L"F2", L"F3", L"F4", L"F5", L"F6", L"F7", L"F8", L"F9",
        L"F10", L"F11", L"F12", L"F13", L"F14", L"F15", L"F16",
        L"Backspace", L"Tab", L"Enter", L"Caps Lock", L"Escape", L"Space",
        L"Page Up", L"Page Down", L"End", L"Home", L"Print Screen",
        L"Insert", L"Delete", L"Num Lock", L"Scroll Lock",
        L"Left Shift", L"Right Shift", L"Left Ctrl", L"Right Ctrl",
        L"Left Alt", L"Right Alt",
    };
    if (code < 1 || code > 103) {
        return L"Right Shift";
    }
    return names[code];
}

std::wstring query_keybind_name() {
    const int code = gui_keybind_from_settings();
    return code == 0 ? L"Right Shift" : key_display_name(code);
}

void add_round_rect(GraphicsPath& path, const RectF& r, float radius) {
    if (radius <= 0.0f) {
        path.AddRectangle(r);
        return;
    }
    const float d = radius * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.GetRight() - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.GetBottom() - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

float ease_out_cubic(float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

Font* make_font(float size_px, INT style) {
    static const wchar_t* names[] = {L"Segoe UI", L"Tahoma", L"Arial"};
    for (const wchar_t* name : names) {
        FontFamily family(name);
        if (!family.IsAvailable()) {
            continue;
        }
        auto* font = new Font(&family, size_px, style, UnitPixel);
        if (font != nullptr && font->GetLastStatus() == Ok) {
            return font;
        }
        delete font;
    }
    return nullptr;
}

// --- window surface --------------------------------------------------------

bool create_surface() {
    HDC screen = GetDC(nullptr);
    g_mem_dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (g_mem_dc == nullptr) {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = g_width;
    info.bmiHeader.biHeight = -g_height; // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    g_dib = CreateDIBSection(g_mem_dc, &info, DIB_RGB_COLORS, &g_bits, nullptr, 0);
    if (g_dib == nullptr || g_bits == nullptr) {
        return false;
    }
    SelectObject(g_mem_dc, g_dib);

    g_canvas = new Bitmap(g_width, g_height, g_width * 4, PixelFormat32bppPARGB,
                          static_cast<BYTE*>(g_bits));
    if (g_canvas == nullptr || g_canvas->GetLastStatus() != Ok) {
        return false;
    }

    g_gfx = new Graphics(g_canvas);
    if (g_gfx == nullptr || g_gfx->GetLastStatus() != Ok) {
        return false;
    }

    g_gfx->SetCompositingMode(CompositingModeSourceOver);
    g_gfx->SetCompositingQuality(CompositingQualityHighQuality);
    g_gfx->SetSmoothingMode(SmoothingModeAntiAlias);
    g_gfx->SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g_gfx->SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g_gfx->SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    return true;
}

void destroy_surface() {
    delete g_gfx;
    g_gfx = nullptr;
    delete g_canvas;
    g_canvas = nullptr;
    if (g_dib != nullptr) {
        DeleteObject(g_dib);
        g_dib = nullptr;
    }
    if (g_mem_dc != nullptr) {
        DeleteDC(g_mem_dc);
        g_mem_dc = nullptr;
    }
    g_bits = nullptr;
}

// --- embedded payload --------------------------------------------------------
//
// libslinky.dll is embedded as RCDATA resource 102 (see the generated
// slinky_payload.rc). LoadLibraryW can only load from a file path, so the bytes
// are written once to %LOCALAPPDATA%\Slinky Rework\libslinky.dll and that path is
// what gets injected. The copy is reused as long as its size matches the payload,
// so a normal launch does not rewrite it: less disk churn, and quieter for the
// antivirus heuristics that watch a freshly written DLL.

std::wstring payload_directory() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD len =
        GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(_countof(buffer)));
    if (len > 0 && len < _countof(buffer)) {
        return (std::filesystem::path(buffer) / L"Slinky Rework").wstring();
    }
    wchar_t temp[MAX_PATH] = {};
    const DWORD tmp = GetTempPathW(static_cast<DWORD>(_countof(temp)), temp);
    if (tmp > 0 && tmp < _countof(temp)) {
        return (std::filesystem::path(temp) / L"Slinky Rework").wstring();
    }
    return std::wstring();
}

bool write_bytes(const std::wstring& path, const void* data, size_t size) {
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.flush();
    return static_cast<bool>(out);
}

// True when the file already holds exactly these bytes. A size-only check would reuse a
// stale copy if the payload changed without changing size, so the content is compared.
bool file_matches(const std::wstring& path, const void* data, size_t size) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) != size) {
        return false;
    }
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) {
        return false;
    }
    const char* bytes = static_cast<const char*>(data);
    std::vector<char> buffer(64 * 1024);
    size_t offset = 0;
    while (offset < size && in) {
        const size_t chunk = min(buffer.size(), size - offset);
        in.read(buffer.data(), static_cast<std::streamsize>(chunk));
        const std::streamsize got = in.gcount();
        if (got <= 0) {
            break;
        }
        if (std::memcmp(buffer.data(), bytes + offset, static_cast<size_t>(got)) != 0) {
            return false;
        }
        offset += static_cast<size_t>(got);
    }
    return offset == size;
}

// Returns an on-disk path holding the embedded libslinky.dll, or an empty string
// if the resource is missing or the file cannot be written.
std::wstring materialize_payload(HINSTANCE instance) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(kPayloadSrcId), RT_RCDATA);
    if (resource == nullptr) {
        return std::wstring();
    }
    const DWORD size = SizeofResource(instance, resource);
    HGLOBAL loaded = LoadResource(instance, resource);
    const void* data = loaded != nullptr ? LockResource(loaded) : nullptr;
    if (data == nullptr || size == 0) {
        return std::wstring();
    }

    const std::wstring dir = payload_directory();
    if (dir.empty()) {
        return std::wstring();
    }

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);

    const std::filesystem::path dest = std::filesystem::path(dir) / L"libslinky.dll";
    if (std::filesystem::exists(dest, ec) && file_matches(dest.wstring(), data, size)) {
        return dest.wstring();
    }
    if (!write_bytes(dest.wstring(), data, size)) {
        return std::wstring();
    }
    return dest.wstring();
}

Bitmap* load_logo(HINSTANCE instance) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(kLogoSrcId), RT_RCDATA);
    if (resource == nullptr) {
        return nullptr;
    }
    const DWORD size = SizeofResource(instance, resource);
    HGLOBAL loaded = LoadResource(instance, resource);
    const void* data = loaded != nullptr ? LockResource(loaded) : nullptr;
    if (data == nullptr || size == 0) {
        return nullptr;
    }

    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory == nullptr) {
        return nullptr;
    }
    void* target = GlobalLock(memory);
    if (target == nullptr) {
        GlobalFree(memory);
        return nullptr;
    }
    std::memcpy(target, data, size);
    GlobalUnlock(memory);

    IStream* stream = nullptr;
    if (CreateStreamOnHGlobal(memory, TRUE, &stream) != S_OK || stream == nullptr) {
        GlobalFree(memory);
        return nullptr;
    }

    // FromStream can keep the stream alive, so clone the decoded image and let the
    // stream (and its HGLOBAL) go. The clone is independent.
    Bitmap* decoded = Bitmap::FromStream(stream);
    Bitmap* logo = nullptr;
    if (decoded != nullptr && decoded->GetLastStatus() == Ok) {
        logo = decoded->Clone(0, 0, static_cast<INT>(decoded->GetWidth()),
                              static_cast<INT>(decoded->GetHeight()), PixelFormat32bppARGB);
        if (logo != nullptr && logo->GetLastStatus() != Ok) {
            delete logo;
            logo = nullptr;
        }
    }
    delete decoded;
    stream->Release();
    return logo;
}

void present() {
    if (g_window == nullptr || g_mem_dc == nullptr) {
        return;
    }
    RECT bounds{};
    GetWindowRect(g_window, &bounds);
    POINT dst{bounds.left, bounds.top};
    POINT src{0, 0};
    SIZE size{g_width, g_height};

    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(g_window, screen, &dst, &size, g_mem_dc, &src, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

// --- injection -------------------------------------------------------------

struct InjectRequest {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring dll_path;
};

DWORD WINAPI inject_thread(LPVOID param) {
    auto* request = static_cast<InjectRequest*>(param);
    auto* result = new slinky::injector::InjectResult(
        slinky::injector::inject_dll(request->pid, request->dll_path));
    const HWND hwnd = request->hwnd;
    delete request;

    if (PostMessageW(hwnd, kMsgInjectDone, 0, reinterpret_cast<LPARAM>(result)) == FALSE) {
        delete result;
    }
    return 0;
}

DWORD pick_target() {
    using slinky::injector::ModuleState;

    const std::vector<slinky::injector::ProcessInfo> list =
        slinky::injector::enumerate_processes({L"javaw.exe", L"java.exe"});

    DWORD titled_jvm = 0;
    DWORD any_jvm = 0;

    for (const auto& process : list) {
        if (process.jvm == ModuleState::Absent) {
            continue;
        }
        const std::wstring title = slinky::injector::to_lower(process.window_title);
        if (title.find(L"minecraft") != std::wstring::npos) {
            return process.pid;
        }
        if (any_jvm == 0) {
            any_jvm = process.pid;
        }
        if (titled_jvm == 0 && !process.window_title.empty()) {
            titled_jvm = process.pid;
        }
    }

    if (titled_jvm != 0) {
        return titled_jvm;
    }
    if (any_jvm != 0) {
        return any_jvm;
    }
    if (list.size() == 1) {
        return list.front().pid;
    }
    return 0;
}

void fail(const std::wstring& text, const std::wstring& detail = std::wstring()) {
    g_phase = Phase::Failed;
    g_phase_start = GetTickCount64();
    g_result_text = text;
    play(g_sound_error);

    if (!detail.empty()) {
        MessageBoxW(g_window, detail.c_str(), L"OpenSlinky", MB_OK | MB_ICONERROR);
    }
}

void start_injection(DWORD pid) {
    std::error_code ec;
    if (!std::filesystem::exists(g_dll_path, ec)) {
        fail(L"No se pudo preparar libslinky.dll (recurso interno).");
        return;
    }

    g_phase = Phase::Injecting;
    g_phase_start = GetTickCount64();
    g_inject_start = g_phase_start;
    g_inject_done = false;

    auto* request = new InjectRequest{g_window, pid, g_dll_path};
    HANDLE thread = CreateThread(nullptr, 0, &inject_thread, request, 0, nullptr);
    if (thread == nullptr) {
        delete request;
        fail(L"No se pudo iniciar la inyección.");
        return;
    }
    CloseHandle(thread);
}

// --- progress --------------------------------------------------------------

float injecting_progress(ULONGLONG now) {
    const double t = static_cast<double>(now - g_inject_start);
    return static_cast<float>(0.9 * (1.0 - std::exp(-t / 650.0)));
}

float current_progress(ULONGLONG now) {
    if (g_inject_done) {
        const double t = static_cast<double>(now - g_inject_done_tick);
        return static_cast<float>(1.0 - (1.0 - g_progress_at_done) * std::exp(-t / 120.0));
    }
    if (g_inject_start != 0) {
        return injecting_progress(now);
    }
    return 0.0f;
}

// --- frame -----------------------------------------------------------------

void render_frame() {
    if (g_gfx == nullptr) {
        return;
    }

    const ULONGLONG now = GetTickCount64();
    const ULONGLONG elapsed = now - g_start;

    if (g_phase == Phase::Hold && elapsed >= kHoldMs) {
        g_phase = Phase::Move;
        g_phase_start = now;
    }
    if (g_phase == Phase::Move && elapsed >= kHoldMs + kMoveMs) {
        g_phase = Phase::Search;
        g_phase_start = now;
        g_last_search = 0;
    }
    if (g_phase == Phase::Search && now - g_last_search >= kSearchRetryMs) {
        g_last_search = now;
        const DWORD pid = pick_target();
        if (pid != 0) {
            start_injection(pid);
        } else if (now - g_phase_start >= kSearchTimeoutMs) {
            fail(L"No se encontró Minecraft. Abre el juego primero.");
        }
    }
    if (g_phase == Phase::Done && now - g_phase_start >= kDoneCloseMs) {
        DestroyWindow(g_window);
        return;
    }

    const float w = static_cast<float>(g_width);
    const float h = static_cast<float>(g_height);

    g_gfx->Clear(Color(0, 0, 0, 0));

    GraphicsPath panel;
    add_round_rect(panel, RectF(0.0f, 0.0f, w, h), scale(kCorner));
    SolidBrush panel_brush(kPanel);
    g_gfx->FillPath(&panel_brush, &panel);

    // The panel covers every pixel up to the edge; only the rounded corners stay
    // transparent. The border is inset by half a pixel so it is not clipped.
    GraphicsPath frame;
    add_round_rect(frame, RectF(0.5f, 0.5f, w - 1.0f, h - 1.0f), scale(kCorner));
    Pen border_pen(kBorder, 1.0f);
    g_gfx->DrawPath(&border_pen, &frame);

    const float reveal = elapsed <= kHoldMs
                             ? 0.0f
                             : ease_out_cubic(static_cast<float>(elapsed - kHoldMs) /
                                              static_cast<float>(kMoveMs));

    const float logo_h = scale(kLogoH);
    const float logo_ar = g_logo != nullptr
                              ? static_cast<float>(g_logo->GetWidth()) /
                                    static_cast<float>(g_logo->GetHeight())
                              : 0.95f;
    const float logo_w = logo_h * logo_ar;
    const float logo_center = (h - logo_h) * 0.5f;
    const float logo_y = logo_center + (scale(kLogoYMoved) - logo_center) * reveal;
    if (g_logo != nullptr) {
        g_gfx->DrawImage(g_logo, RectF((w - logo_w) * 0.5f, logo_y, logo_w, logo_h), 0.0f, 0.0f,
                         static_cast<REAL>(g_logo->GetWidth()),
                         static_cast<REAL>(g_logo->GetHeight()), UnitPixel);
    }

    if (reveal <= 0.001f) {
        present();
        return;
    }

    const BYTE alpha = static_cast<BYTE>(reveal * 255.0f + 0.5f);

    const float bar_w = scale(kBarW);
    const float bar_h = scale(kBarH);
    const float bar_x = (w - bar_w) * 0.5f;
    const float bar_y = scale(kBarY);
    const float bar_r = bar_h * 0.5f;

    GraphicsPath track;
    add_round_rect(track, RectF(bar_x, bar_y, bar_w, bar_h), bar_r);
    SolidBrush track_brush(Color(alpha, kTrack.GetR(), kTrack.GetG(), kTrack.GetB()));
    g_gfx->FillPath(&track_brush, &track);

    // The bar is painted with the logo's own hues, orange through magenta.
    Color stops[5] = {
        Color(alpha, 255, 154, 0),
        Color(alpha, 255, 82, 0),
        Color(alpha, 233, 53, 82),
        Color(alpha, 219, 36, 142),
        Color(alpha, 183, 22, 196),
    };
    REAL positions[5] = {0.0f, 0.28f, 0.52f, 0.78f, 1.0f};
    LinearGradientBrush gradient(RectF(bar_x, bar_y, bar_w, bar_h), stops[0], stops[4],
                                 LinearGradientModeHorizontal);
    gradient.SetInterpolationColors(stops, positions, 5);

    if (g_phase == Phase::Search) {
        // Indeterminate: a pill glides back and forth while we wait for the game.
        const float pill_w = bar_w * 0.34f;
        const float period = 1150.0f;
        const float t = static_cast<float>((now - g_phase_start) % static_cast<ULONGLONG>(period)) /
                        period;
        const float travel = 0.5f - 0.5f * std::cos(t * 2.0f * static_cast<float>(M_PI));
        GraphicsPath pill;
        add_round_rect(pill, RectF(bar_x + (bar_w - pill_w) * travel, bar_y, pill_w, bar_h),
                       bar_r);
        g_gfx->FillPath(&gradient, &pill);
    } else {
        float progress = 0.0f;
        if (g_phase == Phase::Injecting || g_phase == Phase::Done) {
            progress = current_progress(now);
        } else if (g_phase == Phase::Failed) {
            // Freeze where it stopped: a failed inject must not read as complete.
            progress = g_inject_done ? g_progress_at_done : 0.0f;
        }
        float fill_w = bar_w * progress;
        if (fill_w > 0.5f) {
            fill_w = std::max(fill_w, bar_h);
            GraphicsPath fill;
            add_round_rect(fill, RectF(bar_x, bar_y, fill_w, bar_h), bar_r);
            g_gfx->FillPath(&gradient, &fill);
        }
    }

    std::wstring caption;
    Color caption_color = kText;
    switch (g_phase) {
    case Phase::Move:
    case Phase::Injecting:
        caption = L"Inyectando dll..";
        break;
    case Phase::Search:
        caption = L"Buscando Minecraft...";
        break;
    case Phase::Done:
        caption = L"¡Inyectado! Abre el menú con " + g_keybind_name;
        break;
    case Phase::Failed:
        caption = g_result_text;
        caption_color = kTextError;
        break;
    default:
        break;
    }

    if (g_font_caption != nullptr && !caption.empty()) {
        StringFormat format;
        format.SetAlignment(StringAlignmentCenter);
        format.SetLineAlignment(StringAlignmentCenter);
        format.SetFormatFlags(StringFormatFlagsNoWrap);
        format.SetTrimming(StringTrimmingEllipsisCharacter);

        const RectF rect(scale(20.0f), scale(kCaptionY), w - scale(40.0f), scale(kCaptionH));

        if (g_phase == Phase::Failed) {
            // Errors stay solid red so they read clearly.
            SolidBrush text_brush(
                Color(alpha, caption_color.GetR(), caption_color.GetG(), caption_color.GetB()));
            g_gfx->DrawString(caption.c_str(), static_cast<INT>(caption.size()),
                              g_font_caption, rect, &format, &text_brush);
        } else {
            // Shiny text: the caption is painted with the logo's own hues and a bright
            // band sweeps across it (reactbits "shiny text").
            Color stop_colors[5] = {
                Color(alpha, 255, 154, 0),
                Color(alpha, 255, 82, 0),
                Color(alpha, 233, 53, 82),
                Color(alpha, 219, 36, 142),
                Color(alpha, 183, 22, 196),
            };
            REAL stop_pos[5] = {0.0f, 0.28f, 0.52f, 0.78f, 1.0f};
            LinearGradientBrush caption_brush(rect, stop_colors[0], stop_colors[4],
                                              LinearGradientModeHorizontal);
            caption_brush.SetInterpolationColors(stop_colors, stop_pos, 5);
            g_gfx->DrawString(caption.c_str(), static_cast<INT>(caption.size()),
                              g_font_caption, rect, &format, &caption_brush);

            constexpr ULONGLONG kShinePeriodMs = 1800;
            const double phase =
                static_cast<double>(now % kShinePeriodMs) / static_cast<double>(kShinePeriodMs);
            const float band_w = rect.Width * 0.22f;
            const float band_x =
                rect.X - band_w + static_cast<float>(phase) * (rect.Width + band_w * 2.0f);
            const BYTE shine_alpha = static_cast<BYTE>(static_cast<float>(alpha) * 0.6f + 0.5f);
            SolidBrush shine(Color(shine_alpha, 255, 255, 255));
            g_gfx->SetClip(RectF(band_x, rect.Y, band_w, rect.Height));
            g_gfx->DrawString(caption.c_str(), static_cast<INT>(caption.size()),
                              g_font_caption, rect, &format, &shine);
            g_gfx->ResetClip();
        }
    }

    present();
}

// --- window procedure ------------------------------------------------------

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE: {
        g_window = hwnd;
        if (!create_surface()) {
            return -1;
        }

        g_logo = load_logo(GetModuleHandleW(nullptr));
        g_font_caption = make_font(scale(kCaptionSize), FontStyleRegular);

        g_dll_path = materialize_payload(GetModuleHandleW(nullptr));
        if (g_dll_path.empty()) {
            // Last resort: a libslinky.dll next to the executable, for development
            // or when %LOCALAPPDATA% cannot be written.
            const std::filesystem::path sibling =
                std::filesystem::path(slinky::injector::executable_directory()) /
                L"libslinky.dll";
            std::error_code ec;
            if (std::filesystem::exists(sibling, ec)) {
                g_dll_path = sibling.wstring();
            }
        }
        g_keybind_name = query_keybind_name();

        g_start = GetTickCount64();
        SetTimer(hwnd, kFrameTimer, kFrameIntervalMs, nullptr);
        return 0;
    }

    case WM_TIMER:
        if (wparam == kFrameTimer) {
            render_frame();
        }
        return 0;

    case kMsgInjectDone: {
        auto* result = reinterpret_cast<slinky::injector::InjectResult*>(lparam);
        if (result != nullptr) {
            g_inject_done = true;
            g_inject_done_tick = GetTickCount64();
            g_progress_at_done = injecting_progress(g_inject_done_tick);

            if (result->ok) {
                g_phase = Phase::Done;
                g_phase_start = g_inject_done_tick;
                g_result_text = result->message;
                play(g_sound_ok);
            } else {
                fail(L"Inyección fallida.", result->message);
            }
            delete result;
        }
        return 0;
    }

    case WM_LBUTTONDOWN:
        if (g_phase == Phase::Failed) {
            DestroyWindow(hwnd);
            return 0;
        }
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;

    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            DestroyWindow(hwnd);
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT paint{};
        BeginPaint(hwnd, &paint);
        EndPaint(hwnd, &paint);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_DESTROY:
        KillTimer(hwnd, kFrameTimer);
        delete g_font_caption;
        g_font_caption = nullptr;
        delete g_logo;
        g_logo = nullptr;
        destroy_surface();
        g_window = nullptr;
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    HDC screen = GetDC(nullptr);
    const int dpi = screen != nullptr ? GetDeviceCaps(screen, LOGPIXELSX) : 96;
    if (screen != nullptr) {
        ReleaseDC(nullptr, screen);
    }
    g_scale = (dpi > 0 ? dpi : 96) / 96.0f;

    GdiplusStartupInput gdiplus_input;
    if (GdiplusStartup(&g_gdi_token, &gdiplus_input, nullptr) != Ok) {
        return 1;
    }

    // Softer, cleaner pair: a rising open fifth (C5 -> G5) for success, a gentle
    // descending minor third (G4 -> Eb4) for failure, both at a low level.
    const ChimeNote ok_notes[2] = {{0.0, 523.25}, {140.0, 783.99}};
    const ChimeNote error_notes[2] = {{0.0, 392.00}, {150.0, 311.13}};
    g_sound_ok = build_chime(ok_notes, 2, 820.0, 0.28);
    g_sound_error = build_chime(error_notes, 2, 760.0, 0.26);

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = &window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kWindowClass;

    if (RegisterClassExW(&window_class) == 0) {
        GdiplusShutdown(g_gdi_token);
        return 1;
    }

    g_width = pixels(kWindowW);
    g_height = pixels(kWindowH);
    const int x = (GetSystemMetrics(SM_CXSCREEN) - g_width) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - g_height) / 2;

    HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kWindowClass,
                                kWindowTitle, WS_POPUP, x, y, g_width, g_height, nullptr, nullptr,
                                instance, nullptr);
    if (hwnd == nullptr) {
        GdiplusShutdown(g_gdi_token);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    GdiplusShutdown(g_gdi_token);
    return 0;
}
