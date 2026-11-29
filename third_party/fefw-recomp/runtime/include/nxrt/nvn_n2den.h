// SPDX-License-Identifier: GPL-3.0-or-later
// n2den's NVN-HLE as the NVN implementation (instead of this runtime's own NVN back end): the library
// (n2den_nvnhle_bundle.lib, embed.h) owns the Vulkan device and presents into the game window; this
// adapter hands the game n2den's NVN functions through nvn::set_proc_resolver. Built when the runtime is
// configured with NXRT_N2DEN_DIST (the library's distribution folder); otherwise start() returns false.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::gfx { class Overlay; }

namespace nxrt::nvn::n2den {

struct StartDesc {
    void* native_window = nullptr;     // platform::native_hwnd()
    uint32_t width = 0, height = 0;    // client size in pixels
    uint64_t program_id = 0;           // the Switch 2 program (0x0400...)
    const uint8_t* sdk_image = nullptr;  // the loaded sdk module (read for its SDK generation), may be null
    size_t sdk_image_size = 0;
    std::string data_directory;          // n2den's settings, caches and log; empty = "user" beside the executable
};

bool available();                      // built with the library
bool start(const StartDesc& desc, std::string* error = nullptr);
void stop();
bool active();
void resize(uint32_t width, uint32_t height);
// The guest CPU wrote memory the GPU may read outside NVN calls (decoded movie frames).
void notify_cpu_write(uint64_t address, uint64_t size);
// Draws `overlay` (made with Context::foreign) over every frame n2den presents, after its upscaler; null: none.
void set_overlay(gfx::Overlay* overlay);
// The colours of the "Preparing pipelines" splash shown while NVN-HLE builds pipelines before the first frame, as 0xRRGGBB:
// background, border, the bar's sunken track, text, dim text, and the bar's start and end colours. Default: Kirby's
// launcher palette. Call before start(); each game passes its own launcher's colours.
struct SplashTheme { uint32_t bg, border, sunken, text, dim, bar, bar_deep; };
void set_splash_theme(const SplashTheme& theme);
// NVN-HLE's own settings by key and value name ("nvn_upscaler" = "Dlss"; embed.h SetSetting). start() applies the
// player's [nvnhle] choices from nxrt.ini first: upscaler (console | dlss | fsr3 | fsr1 | off), dlss_model, window_filter, vsync.
bool set_setting(const char* key, const char* value);
std::string get_setting(const char* key);
// A PNG of the game's picture (no overlay) at the window's size, written on a library thread. False while one is pending.
bool request_screenshot(const std::string& png_path);

// Debug server for agents (embed.h "Debug server", MCP adapter tools/nvnhle/debug_mcp.py in the NVN-HLE repo). start() starts it
// when [debug] server (NXRT_DEBUG_SERVER, e.g. 127.0.0.1:6546) is set, with the library's tools (screenshot, settings, pipeline
// builds) and the runtime's (src/gfx/nvn/nvn_debug_tools.cpp: status, log_tail, input, input_sequence, record/replay, memory).
// A game adds its own tools (its state probes) with register_debug_tool BEFORE start(). The tool gets the params as JSON text and
// writes either its result as JSON text (return true) or an error message (return false). It runs on the server thread.
using DebugToolFn = bool (*)(void* user, const std::string& params_json, std::string& out);
void register_debug_tool(const char* name, const char* description, const char* input_schema_json, DebugToolFn fn, void* user);

// Bug report recording (F1 menu, and the debug server's record_stop finishes one): works without the server. Start makes
// work/reports/bug-<date>-<time>/ in the game folder (beside the executable), saves start.png and records player 1's controller every guest frame;
// stop writes input.nxin, end.png, log.txt, nxrt.ini, controls.ini, build.json, info.json and a README. `out` = the folder, or
// the error message when they return false.
bool bug_recording_active();
uint64_t bug_recording_frames();
bool bug_record_start(std::string& out);
bool bug_record_stop(std::string& out);

}  // namespace nxrt::nvn::n2den
