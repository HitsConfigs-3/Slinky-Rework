#include "gui/gui_renderer.hpp"
#include "gui/gui_internal.hpp"

#include <cmath>
#include <glad/glad.h>
#include "nanovg.h"
#define NANOVG_GL3
extern "C" {
#include "nanovg_gl.h"
#include "nanovg_gl_utils.h"
}
#include "embedded_assets.hpp"

namespace slinky::gui {

namespace {

// Align mode lookup table matching dword_18015CC0C[3] = {17, 18, 20}
constexpr int kNvgAlignTable[3] = {
    NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE,   // 0 -> 17
    NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE, // 1 -> 18
    NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE,  // 2 -> 20
};

// 20x20 sprite-sheet tile origins inside kImageLogoPng matching 0x180178750 (ptr @ 0x18015CC18):
//   0 = Save (0, 0)
//   1 = Delete (20, 0)
//   2 = Open Folder (40, 0)
//   3 = Load (0, 20)
constexpr math::Vec2f kAtlasTileOrigins[4] = {
    {0.0f, 0.0f},
    {20.0f, 0.0f},
    {40.0f, 0.0f},
    {0.0f, 20.0f},
};

// --- real GPU backdrop blur (liquid glass) ---------------------------------
//
// One capture + one Gaussian blur chain per frame, reused by every panel and by the
// optional background blur (docs/visual-references/README.md §5.3). The capture reads
// the game frame with glBlitFramebuffer into an FBO (never glReadPixels); the blur is a
// separable 5-tap Gaussian in GLSL 1.50 core, the version the NanoVG GL3 context uses.
// Its output alpha is forced to 1.0 because the window framebuffer stores alpha 0, which
// otherwise makes the sampled backdrop fully transparent.
//
// File-scope on purpose: GuiRenderer is pinned to 0x58 bytes, so the GL objects live in
// this owner struct instead of on the struct (AGENTS.md §5.4).
constexpr int kBlurDiv = 4; // the blur chain runs at 1/4 resolution

struct GlassBlur {
    GLuint capture_tex = 0;
    GLuint capture_fbo = 0;
    int capture_w = 0;
    int capture_h = 0;

    GLuint tex[2] = {0, 0};
    GLuint fbo[2] = {0, 0};
    int w = 0;
    int h = 0;

    GLuint program = 0;
    GLuint vao = 0;
    GLint u_tex = -1;
    GLint u_texel = -1;
    GLint u_dir = -1;
    GLint u_saturation = -1;
    GLint u_edge = -1;
    GLint u_do_refract = -1;
    bool program_ready = false;
    bool program_tried = false;

    int image = -1;
    int image_w = 0;
    int image_h = 0;

    // Small tiled monochrome noise used to break up blur banding in the Liquid Glass skin.
    int noise_image = -1;
};
GlassBlur g_glass;

GLuint compile_gl_shader(GLenum type, const char* src) noexcept {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool ensure_blur_program() noexcept {
    if (g_glass.program_tried) {
        return g_glass.program_ready;
    }
    g_glass.program_tried = true;

    // Full-screen triangle from gl_VertexID: no VBO needed, but GL3 core still requires a
    // (possibly empty) VAO bound.
    static const char* kVert =
        "#version 150 core\n"
        "out vec2 vUV;\n"
        "void main() {\n"
        "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
        "    vUV = p;\n"
        "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    // 5-tap linear-sampled Gaussian; weights sum to 1.0. Alpha is forced opaque so the
    // NanoVG image pattern does not sample a fully transparent backdrop. The final pass also
    // applies the reference edge refraction (GlassUI psEdgeDisplace: radial displacement that
    // fades in toward the screen borders) and a small saturation/contrast boost, the visual
    // signature of frosted glass.
    static const char* kFrag =
        "#version 150 core\n"
        "uniform sampler2D uTex;\n"
        "uniform vec2 uTexel;\n"
        "uniform vec2 uDir;\n"
        "uniform float uSaturation;\n"
        "uniform float uEdgeRefract;\n"
        "uniform int uDoRefract;\n"
        "in vec2 vUV;\n"
        "out vec4 fragColor;\n"
        "void main() {\n"
        "    vec2 uv = vUV;\n"
        "    if (uDoRefract == 1 && uEdgeRefract > 0.0) {\n"
        "        vec2 e = min(uv, vec2(1.0) - uv);\n"
        "        float edgeDist = min(e.x, e.y);\n"
        "        float falloff = clamp(1.0 - edgeDist * 6.0, 0.0, 1.0);\n"
        "        falloff = falloff * falloff;\n"
        "        vec2 dir = normalize(uv - vec2(0.5) + vec2(0.0001, 0.0001));\n"
        "        uv += dir * falloff * uEdgeRefract;\n"
        "    }\n"
        "    vec4 c = texture(uTex, uv) * 0.2270270270;\n"
        "    c += texture(uTex, uv + uDir * uTexel * 1.3846153846) * 0.3162162162;\n"
        "    c += texture(uTex, uv - uDir * uTexel * 1.3846153846) * 0.3162162162;\n"
        "    c += texture(uTex, uv + uDir * uTexel * 3.2307692308) * 0.0702702703;\n"
        "    c += texture(uTex, uv - uDir * uTexel * 3.2307692308) * 0.0702702703;\n"
        "    float l = dot(c.rgb, vec3(0.2126, 0.7152, 0.0722));\n"
        "    c.rgb = mix(vec3(l), c.rgb, uSaturation);\n"
        "    fragColor = vec4(c.rgb, 1.0);\n"
        "}\n";

    const GLuint vs = compile_gl_shader(GL_VERTEX_SHADER, kVert);
    const GLuint fs = compile_gl_shader(GL_FRAGMENT_SHADER, kFrag);
    if (vs == 0 || fs == 0) {
        if (vs != 0) glDeleteShader(vs);
        if (fs != 0) glDeleteShader(fs);
        return false;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked == 0) {
        glDeleteProgram(program);
        return false;
    }
    g_glass.program = program;
    g_glass.u_tex = glGetUniformLocation(program, "uTex");
    g_glass.u_texel = glGetUniformLocation(program, "uTexel");
    g_glass.u_dir = glGetUniformLocation(program, "uDir");
    g_glass.u_saturation = glGetUniformLocation(program, "uSaturation");
    g_glass.u_edge = glGetUniformLocation(program, "uEdgeRefract");
    g_glass.u_do_refract = glGetUniformLocation(program, "uDoRefract");
    glGenVertexArrays(1, &g_glass.vao);
    g_glass.program_ready = true;
    return true;
}

void ensure_capture_target(int w, int h) noexcept {
    if (g_glass.capture_tex == 0) {
        glGenTextures(1, &g_glass.capture_tex);
        glGenFramebuffers(1, &g_glass.capture_fbo);
    }
    if (w == g_glass.capture_w && h == g_glass.capture_h) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, g_glass.capture_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, g_glass.capture_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           g_glass.capture_tex, 0);
    g_glass.capture_w = w;
    g_glass.capture_h = h;
}

void ensure_ping_targets(int w, int h) noexcept {
    for (int i = 0; i < 2; ++i) {
        if (g_glass.tex[i] == 0) {
            glGenTextures(1, &g_glass.tex[i]);
            glGenFramebuffers(1, &g_glass.fbo[i]);
        }
    }
    if (w == g_glass.w && h == g_glass.h) {
        return;
    }
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_glass.tex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, g_glass.fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               g_glass.tex[i], 0);
    }
    g_glass.w = w;
    g_glass.h = h;
}

} // namespace

namespace detail {

namespace {
float g_panel_opacity = 1.0f;
float g_corner_radius = 20.0f;
float g_anim_speed = 1.0f;
bool g_reduce_motion = false;
int g_panel_style = 0;
float g_glow = 0.6f;
float g_spotlight = 0.5f;
float g_frost = 0.7f;
bool g_rim = true;
float g_glass_refraction = 0.45f;
float g_glass_rim_glow = 0.60f;
float g_glass_tint = 0.45f;
bool g_glass_highlight = true;
float g_glass_dispersion = 0.25f;
float g_glass_accent[3] = {0.953f, 0.365f, 0.071f};
float g_cursor_x = -1000.0f;
float g_cursor_y = -1000.0f;
bool g_blur_enabled = true;
float g_blur_intensity = 0.7f;
float g_blur_clarity = 0.5f;
bool g_blur_background = false;
float g_blur_background_strength = 0.5f;
bool g_widget_blur = false;
} // namespace

float panel_opacity() noexcept {
    return g_panel_opacity;
}

void set_panel_opacity(float value) noexcept {
    g_panel_opacity = std::fmax(0.0f, std::fmin(1.0f, value));
}

float corner_radius() noexcept {
    return g_corner_radius;
}

void set_corner_radius(float value) noexcept {
    g_corner_radius = std::fmax(0.0f, std::fmin(64.0f, value));
}

float anim_t(float step) noexcept {
    return g_reduce_motion ? 1.0f : (step * g_anim_speed);
}

void set_animation(float speed, bool reduce_motion) noexcept {
    g_anim_speed = std::fmax(0.05f, std::fmin(5.0f, speed));
    g_reduce_motion = reduce_motion;
}

void set_panel_style(int style, float glow, float spotlight, float frost, bool rim) noexcept {
    g_panel_style = style;
    g_glow = std::fmax(0.0f, std::fmin(1.0f, glow));
    g_spotlight = std::fmax(0.0f, std::fmin(1.0f, spotlight));
    g_frost = std::fmax(0.05f, std::fmin(1.0f, frost));
    g_rim = rim;
}

void set_liquid_glass(
    float refraction,
    float rim_glow,
    float tint,
    bool highlight,
    float dispersion,
    float accent_r,
    float accent_g,
    float accent_b) noexcept
{
    g_glass_refraction = std::fmax(0.0f, std::fmin(1.0f, refraction));
    g_glass_rim_glow = std::fmax(0.0f, std::fmin(1.0f, rim_glow));
    g_glass_tint = std::fmax(0.0f, std::fmin(1.0f, tint));
    g_glass_highlight = highlight;
    g_glass_dispersion = std::fmax(0.0f, std::fmin(1.0f, dispersion));
    g_glass_accent[0] = std::fmax(0.0f, std::fmin(1.0f, accent_r));
    g_glass_accent[1] = std::fmax(0.0f, std::fmin(1.0f, accent_g));
    g_glass_accent[2] = std::fmax(0.0f, std::fmin(1.0f, accent_b));
}

void set_cursor(float x, float y) noexcept {
    g_cursor_x = x;
    g_cursor_y = y;
}

void set_blur(bool enabled, float intensity, float clarity) noexcept {
    g_blur_enabled = enabled;
    g_blur_intensity = std::fmax(0.0f, std::fmin(1.0f, intensity));
    g_blur_clarity = std::fmax(0.0f, std::fmin(1.0f, clarity));
}

bool blur_enabled() noexcept {
    return g_blur_enabled;
}

float blur_intensity() noexcept {
    return g_blur_intensity;
}

float blur_clarity() noexcept {
    return g_blur_clarity;
}

void set_blur_background(bool enabled, float strength) noexcept {
    g_blur_background = enabled;
    g_blur_background_strength = std::fmax(0.0f, std::fmin(1.0f, strength));
}

bool blur_background_enabled() noexcept {
    return g_blur_background;
}

float blur_background_strength() noexcept {
    return g_blur_background_strength;
}

bool blur_needed() noexcept {
    return g_blur_enabled || g_blur_background || g_widget_blur;
}

void set_widget_blur(bool enabled) noexcept {
    g_widget_blur = enabled;
}

bool widget_blur_enabled() noexcept {
    return g_widget_blur;
}

void fill_widget_bg(
    const GuiRenderer* renderer,
    const math::Vec4f& rect,
    float radius,
    bool hovered) noexcept
{
    NVGcontext* vg = renderer->vg;
    if (g_widget_blur && g_glass.image > 0) {
        const NVGpaint bg = nvgImagePattern(
            vg, 0.0f, 0.0f, renderer->logical_width, renderer->logical_height, 0.0f,
            g_glass.image, 1.0f);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
        nvgFillPaint(vg, bg);
        nvgFill(vg);
        nvgFillColor(vg, hovered ? nvgRGBAf(0.18f, 0.18f, 0.21f, 0.55f)
                                 : nvgRGBAf(0.10f, 0.10f, 0.13f, 0.52f));
        renderer->fill_rounded_rect(rect, radius);
    } else {
        nvgFillColor(vg, hovered ? color_widget_hover() : color_widget_bg());
        renderer->fill_rounded_rect(rect, radius);
    }
}

void draw_panel(const GuiRenderer* renderer, const math::Vec4f& rect, float radius) noexcept {
    NVGcontext* vg = renderer->vg;

    switch (g_panel_style) {
    case 1: { // Spotlight: blurred glass + strong dark glow + cursor spotlight.
        // Dark glow: a wider, stronger halo behind the panel.
        for (int i = 7; i >= 1; --i) {
            const float e = static_cast<float>(i) * 3.0f;
            const math::Vec4f halo = math::make_rect(
                rect.x - e, rect.y - e, rect.w + e * 2.0f, rect.h + e * 2.0f);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.10f * g_glow));
            renderer->fill_rounded_rect(halo, radius + e);
        }
        if (g_glass.image > 0) {
            const NVGpaint bg = nvgImagePattern(
                vg, 0.0f, 0.0f, renderer->logical_width, renderer->logical_height, 0.0f,
                g_glass.image, 1.0f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
            nvgFillPaint(vg, bg);
            nvgFill(vg);
        } else {
            nvgFillColor(vg, nvgRGBAf(0.08f, 0.08f, 0.10f, 0.9f));
            renderer->fill_rounded_rect(rect, radius);
        }
        nvgFillColor(vg, nvgRGBAf(0.03f, 0.04f, 0.06f, 0.40f + 0.30f * g_frost));
        renderer->fill_rounded_rect(rect, radius);

        // Cursor spotlight: a bright radial that follows the mouse.
        const NVGpaint spot = nvgRadialGradient(
            vg, g_cursor_x, g_cursor_y, 0.0f, rect.w * 0.7f,
            nvgRGBAf(1.0f, 1.0f, 1.0f, 0.22f * g_spotlight),
            nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
        nvgFillPaint(vg, spot);
        nvgFill(vg);

        if (g_rim) {
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f + 0.24f * g_blur_clarity));
            nvgStrokeWidth(vg, 1.0f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, rect.x + 0.5f, rect.y + 0.5f, rect.w - 1.0f, rect.h - 1.0f, radius);
            nvgStroke(vg);
        }
        break;
    }
    case 2: { // Liquid Glass: frosted backdrop + anchored lens + rim + grain + cursor spark.
        // Drop shadow (neutral, offset down) for depth.
        for (int i = 3; i >= 1; --i) {
            const float e = static_cast<float>(i) * 3.0f;
            const math::Vec4f sh = math::make_rect(
                rect.x - e * 0.5f, rect.y + e * 0.7f, rect.w + e, rect.h + e);
            nvgFillColor(vg, nvgRGBAf(
                0.0f, 0.0f, 0.0f, 0.09f * (1.0f - static_cast<float>(i) / 4.0f)));
            renderer->fill_rounded_rect(sh, radius + e);
        }

        // Soft accent bloom behind the panel (Real-Time-Glow-Effect: bright mask + additive).
        // One accent colour only, and only on the glow/rim/highlights (AGENTS.md §5.3).
        if (g_glow > 0.0f) {
            for (int i = 4; i >= 1; --i) {
                const float e = static_cast<float>(i) * 2.5f;
                const float a = 0.035f * g_glow * (1.0f - static_cast<float>(i) / 5.0f);
                const math::Vec4f halo = math::make_rect(
                    rect.x - e, rect.y - e, rect.w + e * 2.0f, rect.h + e * 2.0f);
                nvgFillColor(vg, nvgRGBAf(
                    g_glass_accent[0], g_glass_accent[1], g_glass_accent[2], a));
                renderer->fill_rounded_rect(halo, radius + e);
            }
        }

        // Blurred backdrop drawn as a lens anchored to THIS panel. nvgImagePattern maps the
        // image over [origin, origin+extent]; with origin = centre*(1-zoom) and
        // extent = screen*zoom the magnification is centred on the panel, so the glass samples
        // the correct part of the screen with no lateral shift. The per-fragment edge curvature
        // itself is done in GL (capture_blur), since NanoVG has no fragment shader.
        const float cx = rect.x + rect.w * 0.5f;
        const float cy = rect.y + rect.h * 0.5f;
        if (g_glass.image > 0) {
            const float zoom = 1.0f + g_glass_refraction * 0.05f;
            const float ox = cx * (1.0f - zoom);
            const float oy = cy * (1.0f - zoom);
            const NVGpaint bg = nvgImagePattern(
                vg, ox, oy,
                renderer->logical_width * zoom, renderer->logical_height * zoom,
                0.0f, g_glass.image, 1.0f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
            nvgFillPaint(vg, bg);
            nvgFill(vg);
        } else {
            nvgFillColor(vg, nvgRGBAf(0.06f, 0.07f, 0.10f, 0.92f));
            renderer->fill_rounded_rect(rect, radius);
        }

        // Neutral cool readability tint. Chrome stays accent-free; the accent lives only in the
        // rim/glow/highlights (AGENTS.md §5.3), so the panel body is never tinted purple/blue.
        nvgFillColor(vg, nvgRGBAf(
            0.055f, 0.065f, 0.085f, 0.22f + 0.30f * g_frost * g_glass_tint));
        renderer->fill_rounded_rect(rect, radius);

        // Grain: tiled monochrome noise (AcrylicEverywhere 2% layer) to break up blur banding.
        if (g_glass.noise_image > 0) {
            const NVGpaint grain = nvgImagePattern(
                vg, rect.x, rect.y, 64.0f, 64.0f, 0.0f, g_glass.noise_image, 0.045f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
            nvgFillPaint(vg, grain);
            nvgFill(vg);
        }

        // Angular rim glow: bright top edge, subtle accent, dark bottom for depth.
        // LiquidGlassShader uses sin(atan(y, x)); a vertical gradient approximates it.
        if (g_rim && g_glass_rim_glow > 0.0f) {
            const float rr = 0.62f + 0.38f * g_glass_accent[0];
            const float rg = 0.62f + 0.38f * g_glass_accent[1];
            const float rb = 0.62f + 0.38f * g_glass_accent[2];
            const NVGpaint rim = nvgLinearGradient(
                vg, rect.x, rect.y, rect.x, rect.y + rect.h,
                nvgRGBAf(rr, rg, rb, 0.50f * g_glass_rim_glow),
                nvgRGBAf(rr, rg, rb, 0.02f));
            nvgBeginPath(vg);
            nvgRoundedRect(vg, rect.x + 0.5f, rect.y + 0.5f,
                           rect.w - 1.0f, rect.h - 1.0f, radius);
            nvgStrokePaint(vg, rim);
            nvgStrokeWidth(vg, 1.4f);
            nvgStroke(vg);

            // Dark inner line along the bottom edge for depth.
            nvgBeginPath(vg);
            nvgMoveTo(vg, rect.x + radius, rect.y + rect.h - 1.0f);
            nvgLineTo(vg, rect.x + rect.w - radius, rect.y + rect.h - 1.0f);
            nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.18f));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);

            // Faint chromatic edge on the opposite side (dispersion). A channel-swapped accent
            // reads as cool fringing without introducing a second hue.
            if (g_glass_dispersion > 0.0f) {
                const float inner = (radius > 1.5f) ? (radius - 1.5f) : 0.0f;
                const NVGpaint fringe = nvgLinearGradient(
                    vg, rect.x, rect.y + rect.h, rect.x, rect.y,
                    nvgRGBAf(g_glass_accent[2], g_glass_accent[1], g_glass_accent[0],
                             0.20f * g_glass_dispersion),
                    nvgRGBAf(g_glass_accent[2], g_glass_accent[1], g_glass_accent[0], 0.0f));
                nvgBeginPath(vg);
                nvgRoundedRect(vg, rect.x + 1.5f, rect.y + 1.5f,
                               rect.w - 3.0f, rect.h - 3.0f, inner);
                nvgStrokePaint(vg, fringe);
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);
            }
        }

        // Top inset specular line (GlassUI top highlight).
        if (g_glass_highlight) {
            nvgBeginPath(vg);
            nvgMoveTo(vg, rect.x + radius, rect.y + 1.0f);
            nvgLineTo(vg, rect.x + rect.w - radius, rect.y + 1.0f);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f + 0.16f * g_glass_rim_glow));
            nvgStrokeWidth(vg, 1.2f);
            nvgStroke(vg);
        }

        // Cursor specular: 14 concentric rings from the cursor toward the panel centre, drawn
        // only while the cursor is over the panel (GlassUI custom-widget spark).
        if (g_glass_rim_glow > 0.0f &&
            g_cursor_x >= rect.x && g_cursor_x <= rect.x + rect.w &&
            g_cursor_y >= rect.y && g_cursor_y <= rect.y + rect.h) {
            const float spec = 0.10f * g_glass_rim_glow;
            const int rings = 14;
            float prev = 0.0f;
            for (int si = rings; si >= 1; --si) {
                const float frac = static_cast<float>(si) / static_cast<float>(rings);
                const float rcx = g_cursor_x + (cx - g_cursor_x) * frac;
                const float rcy = g_cursor_y + (cy - g_cursor_y) * frac;
                const float x0 = std::fmax(rcx - rect.w * 0.5f * frac, rect.x);
                const float y0 = std::fmax(rcy - rect.h * 0.5f * frac, rect.y);
                const float x1 = std::fmin(rcx + rect.w * 0.5f * frac, rect.x + rect.w);
                const float y1 = std::fmin(rcy + rect.h * 0.5f * frac, rect.y + rect.h);
                if (x0 >= x1 || y0 >= y1) {
                    continue;
                }
                const float target = spec * (1.0f - frac * frac);
                const float incr = target - prev;
                prev = target;
                if (incr <= 0.003f) {
                    continue;
                }
                nvgBeginPath(vg);
                nvgRoundedRect(vg, x0, y0, x1 - x0, y1 - y0, radius);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, incr));
                nvgFill(vg);
            }
        }
        break;
    }
    default: // Solid
        nvgFillColor(vg, color_card_bg());
        renderer->fill_rounded_rect(rect, radius);
        break;
    }
}

// Matches sub_180031FB0
void draw_atlas_icon(
    const GuiRenderer* renderer,
    const math::Vec4f& rect,
    uint32_t icon_id,
    float alpha) noexcept
{
    NVGcontext* ctx = renderer->vg;
    const uint32_t safe_id = (icon_id < 4u) ? icon_id : 0u;
    const float sx = rect.w / 20.0f;
    const float sy = rect.h / 20.0f;
    const float ox = rect.x - kAtlasTileOrigins[safe_id].x * sx;
    const float oy = rect.y - kAtlasTileOrigins[safe_id].y * sy;
    const float ex = sx * renderer->logo_width;
    const float ey = sy * renderer->logo_height;

    const NVGpaint paint = nvgImagePattern(ctx, ox, oy, ex, ey, 0.0f, renderer->logo_image, alpha);
    nvgBeginPath(ctx);
    nvgRect(ctx, rect.x, rect.y, rect.w, rect.h);
    nvgFillPaint(ctx, paint);
    nvgFill(ctx);
}

// Matches sub_1800320C0 (returns horizontal advance X from nvgText)
float draw_text_adv(
    const GuiRenderer* renderer,
    const math::Vec4f& rect,
    int32_t align_mode,
    uint32_t font_slot,
    const char* text) noexcept
{
    renderer->select_font(font_slot);
    NVGcontext* ctx = renderer->vg;
    const int32_t safe_align = (align_mode >= 0 && align_mode < 3) ? align_mode : 0;
    nvgTextAlign(ctx, kNvgAlignTable[safe_align]);

    float x = rect.x;
    if (safe_align == kTextAlignRightMiddle) {
        x = rect.x + rect.w;
    } else if (safe_align == kTextAlignCenterMiddle) {
        x = static_cast<float>(static_cast<double>(rect.x) + static_cast<double>(rect.w) * 0.5);
    }
    const float y = static_cast<float>(static_cast<double>(rect.y + 1.0f) + static_cast<double>(rect.h) * 0.5);
    return nvgText(ctx, x, y, text, nullptr);
}

// Matches sub_1800321B0 (returns horizontal advance X from nvgText)
float draw_text_range_adv(
    const GuiRenderer* renderer,
    math::Vec4f rect,
    int32_t align_mode,
    uint32_t font_slot,
    const char* start,
    const char* end) noexcept
{
    renderer->select_font(font_slot);
    NVGcontext* ctx = renderer->vg;
    const int32_t safe_align = (align_mode >= 0 && align_mode < 3) ? align_mode : 0;
    nvgTextAlign(ctx, kNvgAlignTable[safe_align]);

    rect.y += 1.0f;
    float x = rect.x;
    if (safe_align == kTextAlignRightMiddle) {
        x = rect.x + rect.w;
    } else if (safe_align == kTextAlignCenterMiddle) {
        x = static_cast<float>(static_cast<double>(rect.x) + static_cast<double>(rect.w) * 0.5);
    }
    const float y = static_cast<float>(static_cast<double>(rect.y) + static_cast<double>(rect.h) * 0.5);
    return nvgText(ctx, x, y, start, end);
}

// Matches sub_180032280
void draw_text_caret(
    const GuiRenderer* renderer,
    const math::Vec4f& rect,
    const NVGcolor& color,
    float blink_speed,
    float stroke_width) noexcept
{
    NVGcontext* ctx = renderer->vg;
    const float phase = static_cast<float>(static_cast<double>(blink_speed) * renderer->frame_time);
    const float alpha = 0.5f + 0.5f * std::sin(phase);

    nvgBeginPath(ctx);
    nvgStrokeColor(ctx, nvgTransRGBAf(color, alpha));
    nvgStrokeWidth(ctx, stroke_width);
    nvgMoveTo(ctx, rect.x, rect.y);
    nvgLineTo(ctx, rect.x, rect.y + rect.h);
    nvgStroke(ctx);
}

// Matches sub_180033CF0 (ease-out quint alpha + 75% dim rect + -50px -> 0px slide-in)
void apply_fade_and_dim_slide(
    const GuiRenderer* renderer,
    float progress) noexcept
{
    NVGcontext* ctx = renderer->vg;
    const float eased = 1.0f - std::pow(1.0f - progress, 5.0f);

    nvgGlobalAlpha(ctx, eased);
    nvgFillColor(ctx, nvgTransRGBAf(color_dim_overlay(), 0.75f * panel_opacity()));
    renderer->fill_rect(math::make_rect(0.0f, 0.0f, renderer->logical_width, renderer->logical_height));
    nvgTranslate(ctx, 0.0f, -50.0f);
    nvgTranslate(ctx, 0.0f, eased * 50.0f);
}

} // namespace detail

// Matches sub_180031310
int GuiRenderer::load_font_memory(
    uint32_t font_slot,
    const char* name,
    const uint8_t* data,
    int32_t size) noexcept
{
    const int handle = nvgCreateFontMem(vg, name, const_cast<unsigned char*>(data), size, 0);
    if (handle == -1) {
        return 6002;
    }
    if (font_slot < 2u) {
        font_handles[font_slot] = handle;
    }
    return 0;
}

// Matches sub_180031360
int GuiRenderer::initialize() noexcept {
    if (!gladLoadGL()) {
        return 6000;
    }

    vg = nvgCreateGL3(NVG_ANTIALIAS | NVG_STENCIL_STROKES);
    if (vg == nullptr) {
        return 6001;
    }

    int err = load_font_memory(
        kFontRegular,
        "regular",
        assets::kFontInterMedium,
        static_cast<int32_t>(assets::kFontInterMedium_size));
    if (err != 0) {
        return err;
    }

    err = load_font_memory(
        kFontBold,
        "bold",
        assets::kFontInterBold,
        static_cast<int32_t>(assets::kFontInterBold_size));
    if (err != 0) {
        return err;
    }

    logo_image = nvgCreateImageMem(
        vg,
        0,
        const_cast<unsigned char*>(assets::kImageLogoPng),
        static_cast<int>(assets::kImageLogoPng_size));
    if (logo_image <= 0) {
        return 6003;
    }

    int img_w = 0;
    int img_h = 0;
    nvgImageSize(vg, logo_image, &img_w, &img_h);
    logo_width = static_cast<float>(img_w);
    logo_height = static_cast<float>(img_h);

    // Tiled monochrome noise used as the Liquid Glass grain (~2% overlay) to break up blur
    // banding without an external asset. AcrylicEverywhere uses a 2% noise layer the same way.
    {
        constexpr int kNoiseSize = 64;
        unsigned char noise[kNoiseSize * kNoiseSize * 4]{};
        unsigned int rng = 0x1234567u;
        for (int i = 0; i < kNoiseSize * kNoiseSize; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const auto v = static_cast<unsigned char>(96u + ((rng >> 24) & 0x3Fu));
            noise[i * 4 + 0] = v;
            noise[i * 4 + 1] = v;
            noise[i * 4 + 2] = v;
            noise[i * 4 + 3] = 255;
        }
        g_glass.noise_image = nvgCreateImageRGBA(
            vg, kNoiseSize, kNoiseSize, NVG_IMAGE_REPEATX | NVG_IMAGE_REPEATY, noise);
    }

    scale = 1.0f;
    return 0;
}

// Matches sub_180031470
void GuiRenderer::shutdown() noexcept {
    if (offscreen_fbo != nullptr) {
        nvgluDeleteFramebuffer(offscreen_fbo);
        offscreen_fbo = nullptr;
    }
    if (vg != nullptr) {
        if (logo_image > 0) {
            nvgDeleteImage(vg, logo_image);
            logo_image = 0;
        }
        if (g_glass.image >= 0) {
            nvgDeleteImage(vg, g_glass.image);
            g_glass.image = -1;
        }
        nvgDeleteGL3(vg);
        vg = nullptr;
    }
    if (g_glass.capture_tex != 0) {
        glDeleteTextures(1, &g_glass.capture_tex);
        g_glass.capture_tex = 0;
    }
    if (g_glass.capture_fbo != 0) {
        glDeleteFramebuffers(1, &g_glass.capture_fbo);
        g_glass.capture_fbo = 0;
    }
    for (int i = 0; i < 2; ++i) {
        if (g_glass.tex[i] != 0) {
            glDeleteTextures(1, &g_glass.tex[i]);
            g_glass.tex[i] = 0;
        }
        if (g_glass.fbo[i] != 0) {
            glDeleteFramebuffers(1, &g_glass.fbo[i]);
            g_glass.fbo[i] = 0;
        }
    }
    if (g_glass.program != 0) {
        glDeleteProgram(g_glass.program);
        g_glass.program = 0;
    }
    if (g_glass.vao != 0) {
        glDeleteVertexArrays(1, &g_glass.vao);
        g_glass.vao = 0;
    }
    if (g_glass.noise_image >= 0) {
        if (vg != nullptr) {
            nvgDeleteImage(vg, g_glass.noise_image);
        }
        g_glass.noise_image = -1;
    }
    g_glass.capture_w = 0;
    g_glass.capture_h = 0;
    g_glass.w = 0;
    g_glass.h = 0;
    g_glass.image_w = 0;
    g_glass.image_h = 0;
    g_glass.program_ready = false;
    g_glass.program_tried = false;
    font_handles[0] = -1;
    font_handles[1] = -1;
}

// Matches sub_1800314D0
void GuiRenderer::set_scale(float ui_scale) noexcept {
    scale = ui_scale;
    logical_width = static_cast<float>(fb_width) / ui_scale;
    logical_height = static_cast<float>(fb_height) / ui_scale;
}

// Matches sub_1800314F0
bool GuiRenderer::update_framebuffer_size(uint32_t width, uint32_t height) noexcept {
    bool recreated = false;
    if (width != static_cast<uint32_t>(fb_width) || height != static_cast<uint32_t>(fb_height)) {
        if (offscreen_fbo != nullptr) {
            nvgluDeleteFramebuffer(offscreen_fbo);
        }
        offscreen_fbo = nvgluCreateFramebuffer(
            vg,
            static_cast<int>(width),
            static_cast<int>(height),
            0);
        recreated = true;
    }
    fb_width = static_cast<int32_t>(width);
    fb_height = static_cast<int32_t>(height);
    return recreated;
}

// Matches sub_180031550
void GuiRenderer::begin_frame(double current_time) noexcept {
    nvgBeginFrame(vg, static_cast<float>(fb_width), static_cast<float>(fb_height), 1.0f);
    nvgScale(vg, scale, scale);
    frame_time = current_time;
}

// Real backdrop blur: capture the game frame once per frame and run a separable Gaussian
// over it, then expose the result to NanoVG as an image. Must run before begin_frame(),
// while the default framebuffer still holds the game frame.
void GuiRenderer::capture_blur(int width, int height) noexcept {
    if (!detail::blur_needed() || vg == nullptr || width <= 0 || height <= 0) {
        return;
    }
    if (!ensure_blur_program()) {
        return;
    }

    // Save everything we touch (AGENTS.md §4: glPushAttrib does not cover FBO, program or
    // VAO bindings in a core context).
    GLint prev_fbo = 0;
    GLint prev_read = 0;
    GLint prev_draw = 0;
    GLint prev_viewport[4] = {0, 0, 0, 0};
    GLint prev_program = 0;
    GLint prev_vao = 0;
    GLint prev_active = 0;
    GLint prev_tex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw);
    glGetIntegerv(GL_VIEWPORT, prev_viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    const int blur_w = (width / kBlurDiv) > 0 ? (width / kBlurDiv) : 1;
    const int blur_h = (height / kBlurDiv) > 0 ? (height / kBlurDiv) : 1;
    ensure_capture_target(width, height);
    ensure_ping_targets(blur_w, blur_h);

    // Capture: game frame -> full-res texture. Blit, never glReadPixels.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_glass.capture_fbo);
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    glUseProgram(g_glass.program);
    glBindVertexArray(g_glass.vao);
    glUniform1i(g_glass.u_tex, 0);
    glViewport(0, 0, blur_w, blur_h);

    // Two H/V iterations make a wide, smooth kernel while staying cheap. The final result
    // always lands in tex[1], so the NanoVG image handle stays valid frame to frame.
    const float radius = 1.0f + detail::blur_intensity() * 1.5f;
    // Frosted-glass signature: a small saturation boost on the sampled backdrop.
    glUniform1f(g_glass.u_saturation, 1.18f);
    // Edge refraction (GlassUI psEdgeDisplace), applied only on the final pass so it is not
    // compounded. Normalized screen units, scaling a little with blur intensity.
    const float edge_refract = 0.006f + detail::blur_intensity() * 0.006f;
    GLuint src = g_glass.capture_tex;
    int src_w = width;
    int src_h = height;
    for (int pass = 0; pass < 4; ++pass) {
        const int dst = pass & 1;
        const bool horizontal = (pass & 1) == 0;
        glBindFramebuffer(GL_FRAMEBUFFER, g_glass.fbo[dst]);
        glBindTexture(GL_TEXTURE_2D, src);
        glUniform2f(g_glass.u_texel, radius / static_cast<float>(src_w),
                    radius / static_cast<float>(src_h));
        glUniform2f(g_glass.u_dir, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : 1.0f);
        glUniform1i(g_glass.u_do_refract, (pass == 3) ? 1 : 0);
        glUniform1f(g_glass.u_edge, edge_refract);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        src = g_glass.tex[dst];
        src_w = blur_w;
        src_h = blur_h;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prev_draw));
    glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);
    glBindVertexArray(static_cast<GLuint>(prev_vao));
    glUseProgram(static_cast<GLuint>(prev_program));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glActiveTexture(static_cast<GLenum>(prev_active));

    if (g_glass.image < 0 || g_glass.image_w != blur_w || g_glass.image_h != blur_h) {
        if (g_glass.image >= 0) {
            nvgDeleteImage(vg, g_glass.image);
            g_glass.image = -1;
        }
        g_glass.image = nvglCreateImageFromHandleGL3(
            vg, g_glass.tex[1], blur_w, blur_h,
            static_cast<int>(NVG_IMAGE_NODELETE) | static_cast<int>(NVG_IMAGE_FLIPY));
        g_glass.image_w = blur_w;
        g_glass.image_h = blur_h;
    }
}

// Matches sub_1800315B0
void GuiRenderer::begin_offscreen_frame(double current_time) noexcept {
    nvgluBindFramebuffer(offscreen_fbo);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, saved_clear_color);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    nvgBeginFrame(vg, static_cast<float>(fb_width), static_cast<float>(fb_height), 1.0f);
    nvgScale(vg, scale, scale);
    frame_time = current_time;
}

// Matches sub_180031650
void GuiRenderer::composite_offscreen(float alpha) noexcept {
    if (offscreen_fbo == nullptr) {
        return;
    }

    // Optional blurred-game backdrop behind everything (Customizer > Appearance). The
    // single per-frame blur texture is stretched over the whole screen, then darkened for
    // readability.
    if (detail::blur_background_enabled() && g_glass.image > 0) {
        const NVGpaint backdrop = nvgImagePattern(
            vg, 0.0f, 0.0f, logical_width, logical_height, 0.0f, g_glass.image, 1.0f);
        nvgBeginPath(vg);
        nvgRect(vg, 0.0f, 0.0f, logical_width, logical_height);
        nvgFillPaint(vg, backdrop);
        nvgFill(vg);

        const float dim = 0.75f * detail::blur_background_strength();
        if (dim > 0.0f) {
            nvgBeginPath(vg);
            nvgRect(vg, 0.0f, 0.0f, logical_width, logical_height);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, dim));
            nvgFill(vg);
        }
    }

    const float effective_alpha = (alpha > 0.0f) ? alpha : 1.0f;
    const NVGpaint paint = nvgImagePattern(
        vg,
        0.0f,
        0.0f,
        logical_width,
        logical_height,
        0.0f,
        offscreen_fbo->image,
        effective_alpha);
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, logical_width, logical_height);
    nvgFillPaint(vg, paint);
    nvgFill(vg);
}

// Matches sub_180031720
void GuiRenderer::end_frame() noexcept {
    nvgEndFrame(vg);
}

// Matches sub_180031730
void GuiRenderer::end_offscreen_frame() noexcept {
    nvgEndFrame(vg);
    nvgluBindFramebuffer(nullptr);
    glClearColor(
        saved_clear_color[0],
        saved_clear_color[1],
        saved_clear_color[2],
        saved_clear_color[3]);
}

// Matches sub_180031780
void GuiRenderer::select_font(uint32_t font_slot) const noexcept {
    if (font_slot < 2u) {
        nvgFontFaceId(vg, font_handles[font_slot]);
    }
}

// Matches sub_180031E20
void GuiRenderer::fill_rect(const math::Vec4f& rect) const noexcept {
    nvgBeginPath(vg);
    nvgRect(vg, rect.x, rect.y, rect.w, rect.h);
    nvgFill(vg);
}

// Matches sub_180031E70
void GuiRenderer::fill_rounded_rect(const math::Vec4f& rect, float radius) const noexcept {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
    nvgFill(vg);
}

// Matches sub_180031F10
void GuiRenderer::stroke_rounded_rect(const math::Vec4f& rect, float radius) const noexcept {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, rect.x, rect.y, rect.w, rect.h, radius);
    nvgStroke(vg);
}

void GuiRenderer::draw_logo_icon(const math::Vec4f& rect, float alpha) const noexcept {
    detail::draw_atlas_icon(this, rect, 0u, alpha);
}

// Matches sub_1800320C0
void GuiRenderer::draw_text(
    const math::Vec4f& rect,
    int32_t align_mode,
    uint32_t font_slot,
    const char* text) const noexcept
{
    detail::draw_text_adv(this, rect, align_mode, font_slot, text);
}

// Matches sub_1800321B0
void GuiRenderer::draw_text_range(
    math::Vec4f rect,
    int32_t align_mode,
    uint32_t font_slot,
    const char* start,
    const char* end) const noexcept
{
    detail::draw_text_range_adv(this, rect, align_mode, font_slot, start, end);
}

void GuiRenderer::draw_checkmark(
    const math::Vec2f& center,
    float radius,
    const NVGcolor& color) const noexcept
{
    nvgBeginPath(vg);
    nvgStrokeColor(vg, color);
    nvgStrokeWidth(vg, 2.0f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgMoveTo(vg, center.x - radius * 0.55f, center.y + radius * 0.05f);
    nvgLineTo(vg, center.x - radius * 0.15f, center.y + radius * 0.45f);
    nvgLineTo(vg, center.x + radius * 0.60f, center.y - radius * 0.40f);
    nvgStroke(vg);
}

void GuiRenderer::draw_fullscreen_dim(float opacity) const noexcept {
    nvgFillColor(vg, nvgTransRGBAf(detail::color_dim_overlay(), opacity));
    fill_rect(math::make_rect(0.0f, 0.0f, logical_width, logical_height));
}

} // namespace slinky::gui
