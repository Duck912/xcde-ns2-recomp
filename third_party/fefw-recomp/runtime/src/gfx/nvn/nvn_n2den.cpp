// SPDX-License-Identifier: GPL-3.0-or-later
// nvn_n2den.h: n2den's NVN-HLE (embed.h) behind nvn::proc_address. Each NVN function the game fetches by
// name gets one of a fixed table of trampolines; a trampoline copies the guest registers into
// N2denNvnhle::GuestRegisters, runs the n2den function and copies the results back.
#include "nxrt/nvn_n2den.h"

#ifdef NXRT_HAVE_N2DEN

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

#include <windows.h>

#include "nvnhle/embed.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn.h"
#include "nxrt/overlay.h"
#include "nxrt/tt.h"

namespace nxrt::nvn::n2den {
namespace debug {   // nvn_debug_tools.cpp
void on_guest_frame();
void maybe_start();
void stop();
}  // namespace debug
namespace {

constexpr const char* kTag = "nvn.n2den";
constexpr size_t kSlots = 1024;  // more than the NVN2 function table (n2den implements ~650)

std::array<std::atomic<int32_t>, kSlots> g_ids{};
// Diagnostics: NXRT_NVN_TRACE_CALLS=<name>[,<name>...] logs those NVN functions' calls (x0..x3 and the guest's return address),
// the first 400 of each (the code that sets a texture's size, for instance).
std::array<const char*, kSlots> g_trace_name{};
std::array<std::atomic<uint32_t>, kSlots> g_trace_count{};
std::atomic<bool> g_active{false};
std::mutex g_mu;
std::unordered_map<std::string, uint64_t> g_addresses;  // name -> thunk address
size_t g_next_slot = 0;

template <size_t I>
void Trampoline(::Ctx* c) {
    N2denNvnhle::GuestRegisters r;
    static_assert(sizeof(r.x) == sizeof(c->x) && sizeof(r.v) == sizeof(c->v));
    std::memcpy(r.x, c->x, sizeof(r.x));
    std::memcpy(r.v, c->v, sizeof(r.v));
    if (const char* tn = g_trace_name[I]; tn != nullptr) {
        // NXRT_NVN_TRACE_ARG1=<hex>: only calls whose second argument is that value (a width, say), with the frame chain.
        static const uint64_t only = [] { const char* v = std::getenv("NXRT_NVN_TRACE_ARG1"); return v ? std::strtoull(v, nullptr, 16) : 0ull; }();
        if ((!only || c->x[1] == only) && g_trace_count[I].fetch_add(1, std::memory_order_relaxed) < 400) {
            char chain[256] = {};
            size_t n = 0;
            uint64_t fp = c->x[29];
            for (int d = 0; d < 8 && fp && (fp & 7) == 0 && mem::is_mapped(fp, 16); ++d) {
                const uint64_t lr = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp + 8));
                n += std::snprintf(chain + n, sizeof(chain) - n, " %llx", (unsigned long long)lr);
                fp = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(fp));
                if (n >= sizeof(chain) - 20) break;
            }
            NXLOG_I(kTag, "trace %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) lr 0x%llx chain%s", tn, (unsigned long long)c->x[0],
                    (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[30], chain);
        }
    }
    N2denNvnhle::Call(g_ids[I].load(std::memory_order_relaxed), r);
    std::memcpy(c->x, r.x, sizeof(uint64_t) * 31);  // x0..x30; sp (x[31]) is the caller's
    std::memcpy(c->v, r.v, sizeof(r.v));
}

template <size_t... I>
constexpr std::array<HleFn, sizeof...(I)> MakeTable(std::index_sequence<I...>) {
    return {&Trampoline<I>...};
}
const std::array<HleFn, kSlots> g_table = MakeTable(std::make_index_sequence<kSlots>{});

uint64_t Resolve(const char* name) {
    if (!g_active.load(std::memory_order_acquire) || name == nullptr) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    if (auto it = g_addresses.find(name); it != g_addresses.end()) return it->second;
    const int32_t id = N2denNvnhle::FindFunction(name);
    if (id < 0) {
        NXLOG_W(kTag, "n2den has no %s: the runtime's own answer is used", name);
        g_addresses.emplace(name, 0);
        return 0;
    }
    if (g_next_slot >= kSlots) {
        NXLOG_E(kTag, "out of trampolines at %s", name);
        return 0;
    }
    const size_t slot = g_next_slot++;
    g_ids[slot].store(id, std::memory_order_relaxed);
    if (const char* tr = std::getenv("NXRT_NVN_TRACE_CALLS"); tr && *tr) {
        const std::string list = std::string{","} + tr + ",";
        if (list.find(std::string{","} + name + ",") != std::string::npos) g_trace_name[slot] = _strdup(name);
    }
    const std::string thunk_name = std::string{"n2den/"} + name;
    const uint64_t address = hle_register(thunk_name.c_str(), g_table[slot]);
    g_addresses.emplace(name, address);
    return address;
}

uint64_t ClockTicks(void*) { return kernel::system_tick(); }
uint64_t TimeNs(void*) {
    const uint64_t t = kernel::system_tick(), hz = kernel::tick_hz();
    return (t / hz) * 1'000'000'000ull + (t % hz) * 1'000'000'000ull / hz;
}
void SleepNs(void*, int64_t ns) { kernel::sleep_ns(ns); }

// A small private view of heap pages (mem::heap_private_view, as this runtime's own pool import does): the
// driver then walks only that mapping when n2den imports a pool (EDEN_NVN_ALIAS_IMPORT=1).
void* MapView(void*, uint64_t address, uint64_t size, void** view) {
    if (!mem::heap_has_section() || address < mem::kHeapBase) return nullptr;
    const uint64_t soff = address - mem::kHeapBase;
    if (soff + size > mem::heap_reserved()) return nullptr;
    const uint64_t voff = soff & ~(mem::kAllocGranularity - 1);
    const uint64_t delta = soff - voff;
    const uint64_t vsize = (delta + size + mem::kAllocGranularity - 1) & ~(mem::kAllocGranularity - 1);
    void* v = mem::heap_private_view(voff, std::min<uint64_t>(vsize, mem::heap_reserved() - voff));
    if (!v) return nullptr;
    *view = v;
    return static_cast<uint8_t*>(v) + delta;
}
void UnmapView(void*, void* view) { mem::heap_private_view_unmap(view); }
// Is guest (= host) address `va` mapped and readable, and up to where (exclusive)? From the runtime's own memory map, without
// VirtualQuery: the NVN-HLE replay asks this for every page of a pool it imports or checks (a VirtualQuery each was ~97% of the replay
// thread in Kirby's races, 2026-11-28). Heap pages count only where the heap's page table says committed read-write (lazy commit).
bool QueryMapped(void*, uint64_t va, uint64_t* end) {
    const mem::VmInfo b = mem::vm_query(va);
    if (b.state == mem::kMemFree || b.state == mem::kMemInaccessible || b.state == mem::kMemIo || (b.perm & 1) == 0) return false;
    const uint64_t page = va & ~uint64_t{0xfff};
    uint64_t e = b.addr + b.size;
    if (b.state == mem::kMemHeap) {
        // The run of committed, readable pages from here (heap_readable_span commits nothing: heap_rw_pages over the rest of a
        // block committed every granted page of it on a lazy heap). When the page table cannot say ([memory] fast_query off,
        // outside its view), VirtualQuery answers, as without this callback.
        uint64_t span_end = 0;
        const int r = mem::heap_readable_span(page, e, &span_end);
        if (r == 0) return false;
        if (r < 0) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!::VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
                (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
                return false;
            span_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
        }
        e = std::min(e, span_end);
    }
    *end = e;
    return true;
}
uint64_t MappingGeneration(void*) { return mem::vm_generation() + mem::heap_epoch(); }

// The player's NVN-HLE choices ([nvnhle] in nxrt.ini, written by the settings page), set before Start reads them.
void ApplyConfiguredSettings() {
    struct Map { const char* ini; const char* setting; const char* fallback; const char* const* from; const char* const* to; int n; };
    static const char* const kUpFrom[] = {"console", "dlss", "fsr3", "fsr1", "off"};
    static const char* const kUpTo[] = {"Auto", "Dlss", "Fsr3", "Fsr1", "Copy"};
    static const char* const kFilterFrom[] = {"bilinear", "bicubic", "lanczos", "fsr", "sgsr", "area"};
    static const char* const kFilterTo[] = {"Bilinear", "Bicubic", "Lanczos", "Fsr", "Sgsr", "Area"};
    static const char* const kVsyncFrom[] = {"mailbox", "fifo", "immediate"};
    static const char* const kVsyncTo[] = {"Mailbox", "Fifo", "Immediate"};
    static const Map kMaps[] = {
        {"upscaler", "nvn_upscaler", "console", kUpFrom, kUpTo, 5},
        {"window_filter", "scaling_filter", "bilinear", kFilterFrom, kFilterTo, 6},
        {"vsync", "use_vsync", "mailbox", kVsyncFrom, kVsyncTo, 3},
    };
    for (const Map& m : kMaps) {
        std::string v = config_get_str("nvnhle", m.ini, m.fallback);
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool known = false;
        for (int i = 0; i < m.n; ++i) {
            if (v == m.from[i]) {
                N2denNvnhle::SetSetting(m.setting, m.to[i]);
                known = true;
            }
        }
        if (!known) NXLOG_W("n2den", "[nvnhle] %s = %s is not one of its values: NVN-HLE's default", m.ini, v.c_str());
    }
    // The DLSS model is read once, from the environment (nvn_dlss.cpp Preset): default K, "default" = the driver's choice
    // NXRT_NVNHLE_SETTINGS=<key>=<value>[;...]: any NVN-HLE setting by its n2den name (resolution_setup=Res3_2X, ...).
    if (const char* extra = std::getenv("NXRT_NVNHLE_SETTINGS"); extra && *extra) {
        std::string all = extra;
        size_t pos = 0;
        while (pos <= all.size()) {
            const size_t end = std::min(all.find(';', pos), all.size());
            const std::string item = all.substr(pos, end - pos);
            const size_t eq = item.find('=');
            if (eq != std::string::npos) {
                const std::string key = item.substr(0, eq), val = item.substr(eq + 1);
                const bool ok = N2denNvnhle::SetSetting(key.c_str(), val.c_str());
                NXLOG_I("n2den", "NVN-HLE setting %s = %s%s", key.c_str(), val.c_str(), ok ? "" : " (refused)");
            }
            pos = end + 1;
        }
    }
    std::string model = config_get_str("nvnhle", "dlss_model", "K");
    if (!std::getenv("EDEN_NX2_DLSS_PRESET")) _putenv_s("EDEN_NX2_DLSS_PRESET", model == "default" ? "default" : model.substr(0, 1).c_str());
    // A frame-rate unlock above 60 (XC:DE: [xcde] fps, xc2_boot.cpp arm_frame_rate_xcde): NVN-HLE's display counts present
    // intervals at that rate (0 = unlocked: a shown frame frees its slot at once), else it paces presents at 60 Hz.
    // _putenv_s also sets the Windows environment block, which NVN-HLE reads (functions_window.cpp DisplayPeriodNs).
    const int64_t fps = config_get_int("xcde", "fps", 60);
    if (!std::getenv("EDEN_NX2_DISPLAY_HZ") && fps != 60) _putenv_s("EDEN_NX2_DISPLAY_HZ", std::to_string(fps <= 0 ? 0 : fps).c_str());
}

// Frames NVN-HLE has presented (the overlay is drawn into each one): the first-start splash watches their rate. The runtime's
// own frame tick (diag_frame_tick) does not advance on the NVN-HLE path.
std::atomic<uint64_t> g_presented{0};

// The play overlay over n2den's frames (n2den's replay thread).
void OverlayRecord(void* user, const N2denNvnhle::OverlayDevice& d, const N2denNvnhle::OverlayFrame& f) {
    g_presented.fetch_add(1, std::memory_order_relaxed);
    gfx::Overlay::ForeignDevice fd;
    fd.instance = static_cast<VkInstance>(d.instance);
    fd.physical = static_cast<VkPhysicalDevice>(d.physical);
    fd.device = static_cast<VkDevice>(d.device);
    fd.api_version = d.api_version;
    fd.queue_family = d.queue_family;
    fd.queue = static_cast<VkQueue>(d.queue);
    fd.get_instance_proc_addr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(d.get_instance_proc_addr);
    fd.lock_queue = d.lock_queue;
    gfx::Overlay::ForeignFrame ff;
    ff.cmd = static_cast<VkCommandBuffer>(f.cmdbuf);
    ff.image = reinterpret_cast<VkImage>(f.image);
    ff.framebuffer = reinterpret_cast<VkFramebuffer>(f.framebuffer);
    ff.format = static_cast<VkFormat>(f.format);
    ff.extent = {f.width, f.height};
    static_cast<gfx::Overlay*>(user)->draw_foreign(fd, ff);
}
void OverlayRelease(void* user) { static_cast<gfx::Overlay*>(user)->release_foreign(); }


// ---- Pipeline loading splash ----------------------------------------------------------------------------------------------
// While NVN-HLE rebuilds its pipeline cache and precompiles the shader store before the first frame (the game window stays
// black), a small window over the game shows the exe's icon, a bar and the count, in the launcher's colours. Its own
// thread and message loop; the library's workers only store the numbers and post a repaint.
// First start (no shader store on disk yet: a new install, or a cleared cache): there is nothing to precompile, and the game
// waits on pipelines NVN-HLE builds in the background while it loads (over a minute behind the loading screen, measured
// 2026-11-28 on a fresh package install). The splash then shows NVN-HLE's own count of background builds (GetPipelineBuilds)
// and a clock, and closes once that queue has stayed empty for a few seconds.
// The window belongs to the game window (owned, not top-most): it stays above the game only, hides with it, and follows it.
namespace splash {
std::atomic<size_t> g_done{0}, g_total{0};
std::atomic<bool> g_open{false}, g_closing{false};
// First-start timer state, reset for every session by OpenIfFirstStart (they were function statics that survived a restart of
// the library within the process).
double g_last_t = 0, g_empty_since = -1;
int g_logged = -1;
// The readiness window: one sample per timer tick (NVN-HLE's GetPipelineReadiness), the last few seconds.
struct ReadySample { double t; uint64_t presents, skipped, stall_us; };
std::deque<ReadySample> g_ready;
// Hidden after the game presented normally; shown again while it is held up by pipelines (the first 10 minutes).
bool g_hidden = false;
double g_bad_since = -1;
double g_good_since = -1;   // presenting since (hides only after a second of it: no flicker between holds)
std::atomic<bool> g_first{false};                              // first-start mode (no count to show)
std::chrono::steady_clock::time_point g_first_since;            // set before the splash thread starts
std::atomic<HWND> g_hwnd{nullptr};
HWND g_owner = nullptr;

// The launcher's colours (set_splash_theme from the game's boot code; the default is Kirby's launcher palette). kGold and
// kGoldDeep are the bar's two ends whatever the theme.
COLORREF kBg = RGB(0xf0, 0xea, 0xd6), kBorder = RGB(0xd2, 0xb4, 0x8c), kSunken = RGB(0xe8, 0xdd, 0xc2),
         kText = RGB(0x20, 0x1b, 0x42), kDim = RGB(0x5a, 0x50, 0x70), kGold = RGB(0xe9, 0xc8, 0x4a),
         kGoldDeep = RGB(0x8a, 0x5a, 0x00);
constexpr int kW = 480, kH = 168;

void Paint(HWND h) {
    PAINTSTRUCT ps;
    HDC wdc = ::BeginPaint(h, &ps);
    HDC dc = ::CreateCompatibleDC(wdc);
    HBITMAP bmp = ::CreateCompatibleBitmap(wdc, kW, kH);
    HGDIOBJ old_bmp = ::SelectObject(dc, bmp);
    RECT all{0, 0, kW, kH};
    HBRUSH bg = ::CreateSolidBrush(kBg);
    ::FillRect(dc, &all, bg);
    ::DeleteObject(bg);
    HBRUSH frame = ::CreateSolidBrush(kBorder);
    ::FrameRect(dc, &all, frame);
    ::DeleteObject(frame);

    static HICON icon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 96, 96, 0));
    if (icon) ::DrawIconEx(dc, 28, (kH - 96) / 2, icon, 96, 96, 0, nullptr, DI_NORMAL);

    const bool first = g_first.load();
    uint64_t q_pending = 0, q_done = 0;
    const bool have_queue = first && N2denNvnhle::GetPipelineBuilds(q_pending, q_done) && q_done + q_pending > 0;
    const size_t done = have_queue ? static_cast<size_t>(q_done) : g_done.load();
    const size_t total = have_queue ? static_cast<size_t>(q_done + q_pending) : g_total.load();
    const double frac = total ? std::min(1.0, static_cast<double>(done) / static_cast<double>(total)) : 0.0;
    const double since = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_first_since).count();
    const int x0 = 148, x1 = kW - 32;
    ::SetBkMode(dc, TRANSPARENT);
    HFONT big = ::CreateFontW(-22, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT small = ::CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old_font = ::SelectObject(dc, big);
    ::SetTextColor(dc, kText);
    RECT r1{x0, 38, x1, 70};
    ::DrawTextW(dc, first ? L"Preparing pipelines" : L"Compiling pipelines", -1, &r1, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    if (first) {   // the clock, right-aligned on the title row in the small font
        HGDIOBJ prev = ::SelectObject(dc, small);
        ::SetTextColor(dc, kDim);
        wchar_t clock[16];
        const int sec = static_cast<int>(since);
        swprintf(clock, 16, L"%d:%02d", sec / 60, sec % 60);
        ::DrawTextW(dc, clock, -1, &r1, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        ::SelectObject(dc, prev);
        ::SetTextColor(dc, kText);
    }

    // The bar: a sunken track and a gold fill that deepens towards its end (the launcher's build bar).
    RECT track{x0, 82, x1, 92};
    HBRUSH sunk = ::CreateSolidBrush(kSunken);
    ::FillRect(dc, &track, sunk);
    ::DeleteObject(sunk);
    // First start: no total to count against, so a segment a third of the track wide sweeps across it every 1.6 s.
    const int width = x1 - x0, seg = width / 3;
    const int sweep = static_cast<int>(std::fmod(since, 1.6) / 1.6 * (width + seg)) - seg;
    const bool sweeping = first && !have_queue;   // nothing counted yet: a moving segment
    const int from = sweeping ? std::max(0, sweep) : 0;
    const int fill = sweeping ? std::min(width, sweep + seg) : static_cast<int>(width * frac);
    for (int i = from; i < fill; ++i) {
        const double k = static_cast<double>(i) / std::max(1, x1 - x0);
        const COLORREF c = RGB(static_cast<int>(GetRValue(kGold) + (GetRValue(kGoldDeep) - GetRValue(kGold)) * k),
                               static_cast<int>(GetGValue(kGold) + (GetGValue(kGoldDeep) - GetGValue(kGold)) * k),
                               static_cast<int>(GetBValue(kGold) + (GetBValue(kGoldDeep) - GetBValue(kGold)) * k));
        HPEN pen = ::CreatePen(PS_SOLID, 1, c);
        HGDIOBJ op = ::SelectObject(dc, pen);
        ::MoveToEx(dc, x0 + i, track.top, nullptr);
        ::LineTo(dc, x0 + i, track.bottom);
        ::SelectObject(dc, op);
        ::DeleteObject(pen);
    }

    ::SelectObject(dc, small);
    ::SetTextColor(dc, kDim);
    wchar_t line[160];
    if (first && have_queue) {
        swprintf(line, 160, L"%zu / %zu pipelines  (%d%%)", done, total, static_cast<int>(frac * 100.0));
    } else if (first) {
        swprintf(line, 160, L"First start only: this can take a few minutes.");
    } else {
        swprintf(line, 160, L"%zu / %zu  (%d%%)", done, total, static_cast<int>(frac * 100.0));
    }
    RECT r2{x0, 100, x1, 122};
    ::DrawTextW(dc, line, -1, &r2, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT r3{x0, 122, x1, 144};
    const bool holding = first && N2denNvnhle::GetPipelineReadiness().holding;
    ::DrawTextW(dc, holding ? L"The game is paused until the pipelines are ready."
                    : first ? L"First start only; later starts are quick." : L"First start takes a while; later starts are quick.", -1, &r3,
                DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    ::SelectObject(dc, old_font);
    ::DeleteObject(big);
    ::DeleteObject(small);

    ::BitBlt(wdc, 0, 0, kW, kH, dc, 0, 0, SRCCOPY);
    ::SelectObject(dc, old_bmp);
    ::DeleteObject(bmp);
    ::DeleteDC(dc);
    ::EndPaint(h, &ps);
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: Paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: return HTCAPTION;   // drag it anywhere
    case WM_APP + 1: ::InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_TIMER: {
        // Follow the game window (centred on it), hide while it is minimised.
        RECT o{};
        if (g_owner && ::GetWindowRect(g_owner, &o)) {
            if (::IsIconic(g_owner)) {
                if (::IsWindowVisible(h)) ::ShowWindow(h, SW_HIDE);
            } else {
                const int x = o.left + ((o.right - o.left) - kW) / 2, y = o.top + ((o.bottom - o.top) - kH) / 2;
                RECT me{};
                ::GetWindowRect(h, &me);
                if (me.left != x || me.top != y) ::SetWindowPos(h, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                if (!g_hidden && !::IsWindowVisible(h)) ::ShowWindow(h, SW_SHOWNOACTIVATE);
            }
        }
        if (!g_first.load()) return 0;
        // First start: closes once the game presents normally (below); 10 minutes close it regardless, and a double-click on it
        // closes it at once.
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_first_since).count();
        uint64_t pending = 0, done = 0;
        N2denNvnhle::GetPipelineBuilds(pending, done);   // shown on the splash; the close rule below does not use it
        // Close when the game is presenting normally, not when the build queue is momentarily empty (XC:DE's queue was empty
        // after 8 s with 50 of its pipelines built; the game had not asked for the rest yet). Over the last 3 s: at least 12
        // presents with no gap over 0.5 s, no draw skipped for an unbuilt pipeline, under 150 ms of the replay thread compiling
        // or waiting for pipelines, and no such stall now. The game keeps running behind the splash either way.
        const N2denNvnhle::PipelineReadiness rd = N2denNvnhle::GetPipelineReadiness();
        g_ready.push_back({t, rd.presents, rd.skipped_draws, rd.stall_us});
        while (!g_ready.empty() && t - g_ready.front().t > 3.5) g_ready.pop_front();
        bool ready = false;
        uint64_t win_presents = 0, win_skipped = 0, win_stall_ms = 0;
        double win_gap = 0;
        {
            size_t first = 0;   // the oldest sample at least 3 s old
            while (first + 1 < g_ready.size() && t - g_ready[first + 1].t >= 3.0) ++first;
            const ReadySample& a = g_ready[first];
            const ReadySample& b = g_ready.back();
            if (t >= 3.0 && b.t - a.t >= 3.0) {
                win_presents = b.presents - a.presents;
                win_skipped = b.skipped - a.skipped;
                win_stall_ms = (b.stall_us - a.stall_us) / 1000;
                double last_change = a.t;
                for (size_t k = first + 1; k < g_ready.size(); ++k) {
                    if (g_ready[k].presents != g_ready[k - 1].presents) {
                        win_gap = std::max(win_gap, g_ready[k].t - last_change);
                        last_change = g_ready[k].t;
                    }
                }
                win_gap = std::max(win_gap, b.t - last_change);
                ready = win_presents >= 12 && win_gap <= 0.5 && win_skipped == 0 && win_stall_ms < 150 && rd.stall_active == 0;
            }
        }
        if (static_cast<int>(t) / 5 != g_logged) {
            g_logged = static_cast<int>(t) / 5;
            NXLOG_I(kTag, "first start: %.0f s, pipelines built %llu, queued %llu, frames presented %llu; last 3 s: %llu presents, "
                          "longest gap %.2f s, %llu draws skipped, %llu ms pipeline stalls; a stall in progress for %llu ms",
                    t, static_cast<unsigned long long>(done), static_cast<unsigned long long>(pending),
                    static_cast<unsigned long long>(g_presented.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(win_presents), win_gap, static_cast<unsigned long long>(win_skipped),
                    static_cast<unsigned long long>(win_stall_ms), static_cast<unsigned long long>(rd.stall_ms));
        }
        if (t >= 600.0) {
            NXLOG_I(kTag, "first start: splash closed after %.0f s (time limit, %llu pipelines built)", t,
                    static_cast<unsigned long long>(done));
            ::DestroyWindow(h);
            return 0;
        }
        // First start: the splash shows only while the game is paused (the user saw "Preparing pipelines" over a playing
        // opening film): while NVN-HLE holds the game at its present, or while the game presented fewer than 3 frames in
        // the last second (before its first frame, or stalled on pipelines). It hides once the game has presented for a second.
        if (rd.holding) nxrt::diag_progress();   // the game waits at its present on purpose: not a freeze
        bool presenting = false;
        if (g_ready.size() >= 2) {
            size_t k = g_ready.size() - 1;
            while (k > 0 && t - g_ready[k - 1].t <= 1.0) --k;
            presenting = g_ready.back().t - g_ready[k].t >= 0.5 && g_ready.back().presents - g_ready[k].presents >= 3;
        }
        const bool paused = rd.holding || !presenting;
        if (paused) {
            if (g_bad_since < 0) g_bad_since = t;
            g_good_since = -1;
        } else {
            g_bad_since = -1;
            if (g_good_since < 0) g_good_since = t;
        }
        if (!g_hidden && !paused && t - g_good_since >= 1.0) {
            g_hidden = true;
            ::ShowWindow(h, SW_HIDE);
            NXLOG_I(kTag, "first start: splash hidden after %.0f s (the game presents, %llu pipelines built)", t,
                    static_cast<unsigned long long>(done));
        } else if (g_hidden && paused && (rd.holding || t - g_bad_since >= 0.5)) {
            g_hidden = false;
            ::ShowWindow(h, SW_SHOWNOACTIVATE);
            NXLOG_I(kTag, "first start: splash shown after %.0f s (%s)", t,
                    rd.holding ? "the game is held while pipelines build" : "the game is not presenting");
        }
        if (t - g_last_t >= 0.03) {
            g_last_t = t;
            ::InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_NCLBUTTONDBLCLK: ::DestroyWindow(h); return 0;   // the player can always dismiss it
    case WM_APP + 2: ::DestroyWindow(h); return 0;
    case WM_DESTROY: ::PostQuitMessage(0); return 0;
    }
    return ::DefWindowProcW(h, m, w, l);
}

void Run() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"NxrtShaderSplash";
    ::RegisterClassW(&wc);
    RECT o{};
    if (!g_owner || !::GetWindowRect(g_owner, &o)) {
        o = {0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    }
    const int x = o.left + ((o.right - o.left) - kW) / 2, y = o.top + ((o.bottom - o.top) - kH) / 2;
    // Owned by the game window, not top-most: it stays above the game only (other programs can cover it) and hides with it.
    HWND h = ::CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Compiling pipelines", WS_POPUP, x, y, kW, kH,
                               g_owner, nullptr, wc.hInstance, nullptr);
    if (!h) { g_open.store(false); return; }
    g_hwnd.store(h);
    if (g_closing.load()) ::PostMessageW(h, WM_APP + 2, 0, 0);
    ::SetTimer(h, 1, 33, nullptr);   // follow the game window; first start: the count and the clock
    ::ShowWindow(h, SW_SHOWNOACTIVATE);
    MSG msg;
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    g_hwnd.store(nullptr);
    g_first.store(false);
    g_open.store(false);   // a later session may open it again
}

// Closes the splash if it is open (start failed, or the library stops): it must not outlive its session.
void Close() {
    g_closing.store(true);
    if (HWND h = g_hwnd.load()) ::PostMessageW(h, WM_APP + 2, 0, 0);
}

// stage: VideoCore::LoadCallbackStage (2 complete, 5 building pipelines).
void OnProgress(void*, int stage, size_t value, size_t total) {
    if (stage == 2) {
        if (g_first.load()) return;   // the (empty) preload ended; the first-start splash waits for the build queue
        g_closing.store(true);
        if (HWND h = g_hwnd.load()) ::PostMessageW(h, WM_APP + 2, 0, 0);
        return;
    }
    if (stage != 5 || total == 0) return;
    g_first.store(false);             // a store after all (a partial one): show the count instead
    g_done.store(value);
    g_total.store(total);
    if (!g_open.exchange(true)) {
        g_closing.store(false);
        std::thread(Run).detach();
    }
    if (HWND h = g_hwnd.load()) ::PostMessageW(h, WM_APP + 1, 0, 0);
}

// Opens the first-start splash when the title has no shader store under <data dir>\cache\shader\<program id>.
void OpenIfFirstStart(const std::string& data_dir, uint64_t program_id) {
    char id[17];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(program_id));
    // Where NVN-HLE keeps it: EDEN_NX2_NVN_CACHE_DIR when set (the library then uses that folder as it is), else
    // <data dir>\cache\shader\<program id>.
    const char* own_dir = std::getenv("EDEN_NX2_NVN_CACHE_DIR");
    const std::string store = (own_dir && *own_dir) ? std::string{own_dir} + "\\nvn_shader_store.bin"
                                                    : data_dir + "\\cache\\shader\\" + id + "\\nvn_shader_store.bin";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    const bool have = ::GetFileAttributesExA(store.c_str(), GetFileExInfoStandard, &fa) &&
                      (static_cast<uint64_t>(fa.nFileSizeHigh) << 32 | fa.nFileSizeLow) >= 1024;
    if (have || !nxrt::config_get_bool("nvnhle", "first_start_splash", true)) return;
    NXLOG_I(kTag, "no shader store yet (%s): first start, the pipelines are built before the first frame", store.c_str());
    g_first_since = std::chrono::steady_clock::now();
    g_last_t = 0;
    g_empty_since = -1;
    g_logged = -1;
    g_ready.clear();
    g_hidden = false;
    g_bad_since = -1;
    g_good_since = -1;
    g_first.store(true);
    if (!g_open.exchange(true)) {
        g_closing.store(false);
        std::thread(Run).detach();
    }
}
}  // namespace splash
}  // namespace

bool available() { return true; }

bool start(const StartDesc& desc, std::string* error) {
    N2denNvnhle::StartInfo info;
    info.native_window = desc.native_window;
    info.width = desc.width;
    info.height = desc.height;
    info.program_id = desc.program_id;
    info.sdk_image = desc.sdk_image;
    info.sdk_image_size = desc.sdk_image_size;
    // Never n2den's own %APPDATA% folder: its settings, caches and log stay with this executable.
    std::string data_dir = desc.data_directory;
    if (data_dir.empty()) {
        char exe[MAX_PATH] = {};
        const DWORD n = ::GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string dir(exe, n);
        const size_t slash = dir.find_last_of("\\/");
        data_dir = (slash == std::string::npos ? std::string{"."} : dir.substr(0, slash)) + "\\user";
    }
    info.data_directory = data_dir.c_str();
    info.host.guest_clock_ticks = ClockTicks;
    info.host.guest_time_ns = TimeNs;
    info.host.sleep_guest_ns = SleepNs;
    info.host.map_view = MapView;
    info.host.unmap_view = UnmapView;
    info.host.on_guest_frame = [](void*) { debug::on_guest_frame(); };
    if (nxrt::config_get_bool("nvnhle", "fast_mapping_query", true)) {   // NXRT_NVNHLE_FAST_MAPPING_QUERY=0: VirtualQuery as before
        info.host.query_mapped = QueryMapped;
        info.host.mapping_generation = MappingGeneration;
    }
    std::string err;
    // Deterministic test runs: the guest sleep advances virtual time without waiting, so NVN-HLE's first-start hold
    // (it sleeps through sleep_guest_ns) would spin. Off there; the library reads the process environment.
    if (nxrt::tt::deterministic()) ::SetEnvironmentVariableA("EDEN_NX2_NVN_FIRST_START_HOLD", "0");
    ApplyConfiguredSettings();
    splash::g_owner = static_cast<HWND>(desc.native_window);
    N2denNvnhle::SetLoadProgress(&splash::OnProgress, nullptr);
    splash::OpenIfFirstStart(data_dir, desc.program_id);
    if (!N2denNvnhle::Start(info, &err)) {
        splash::Close();
        NXLOG_E(kTag, "n2den NVN-HLE failed to start: %s", err.c_str());
        if (error) *error = err;
        return false;
    }
    g_active.store(true, std::memory_order_release);
    set_proc_resolver(&Resolve);
    NXLOG_I(kTag, "n2den NVN-HLE started: %zu NVN functions, %ux%u", N2denNvnhle::FunctionCount(), desc.width, desc.height);
    NXLOG_I(kTag, "NVN-HLE settings: upscaler %s, window scaler %s, vsync %s, DLSS model %s", N2denNvnhle::GetSetting("nvn_upscaler").c_str(),
            N2denNvnhle::GetSetting("scaling_filter").c_str(), N2denNvnhle::GetSetting("use_vsync").c_str(),
            std::getenv("EDEN_NX2_DLSS_PRESET") ? std::getenv("EDEN_NX2_DLSS_PRESET") : "K");
    debug::maybe_start();
    return true;
}

void stop() {
    if (!g_active.exchange(false)) return;
    debug::stop();
    splash::Close();
    set_proc_resolver(nullptr);
    N2denNvnhle::Stop();
}

bool active() { return g_active.load(std::memory_order_acquire); }

void resize(uint32_t width, uint32_t height) {
    if (active()) N2denNvnhle::Resize(width, height);
}

static std::atomic<gfx::Overlay*> g_overlay{nullptr};   // set_overlay: the screenshot note goes on it

bool request_screenshot(const std::string& png_path) {
    auto* path = new std::string(png_path);
    const bool ok = N2denNvnhle::RequestScreenshot(0, 0, [](void* user, const uint8_t* bgra, uint32_t w, uint32_t h) {
        std::unique_ptr<std::string> p(static_cast<std::string*>(user));
        if (!bgra) {
            NXLOG_W(kTag, "screenshot %s failed", p->c_str());
            return;
        }
        std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
        for (size_t i = 0; i < rgba.size(); i += 4) {
            rgba[i] = bgra[i + 2];
            rgba[i + 1] = bgra[i + 1];
            rgba[i + 2] = bgra[i];
            rgba[i + 3] = 255;
        }
        const bool saved = gfx::save_png_rgba(*p, rgba.data(), w, h);
        if (saved) NXLOG_I(kTag, "screenshot %s (%ux%u)", p->c_str(), w, h);
        else NXLOG_W(kTag, "screenshot %s could not be written", p->c_str());
        if (gfx::Overlay* o = g_overlay.load()) {
            const size_t slash = p->find_last_of("\\/");
            o->show_toast(saved ? "Screenshot saved: " + p->substr(slash == std::string::npos ? 0 : slash + 1) : "Screenshot failed");
        }
    }, path);
    if (!ok) delete path;
    return ok;
}

bool set_setting(const char* key, const char* value) { return N2denNvnhle::SetSetting(key, value); }
std::string get_setting(const char* key) { return N2denNvnhle::GetSetting(key); }

void set_splash_theme(const SplashTheme& t) {
    const auto c = [](uint32_t rgb) { return RGB((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff); };
    splash::kBg = c(t.bg); splash::kBorder = c(t.border); splash::kSunken = c(t.sunken);
    splash::kText = c(t.text); splash::kDim = c(t.dim); splash::kGold = c(t.bar); splash::kGoldDeep = c(t.bar_deep);
}

void set_overlay(gfx::Overlay* overlay) {
    g_overlay.store(overlay);
    if (!overlay) {
        N2denNvnhle::SetOverlay(nullptr);
        return;
    }
    N2denNvnhle::OverlayCallbacks cb;
    cb.user = overlay;
    cb.record = &OverlayRecord;
    cb.release_device = &OverlayRelease;
    N2denNvnhle::SetOverlay(&cb);
}

void notify_cpu_write(uint64_t address, uint64_t size) {
    if (active()) N2denNvnhle::NotifyCpuWrite(address, size);
}

}  // namespace nxrt::nvn::n2den

#else  // NXRT_HAVE_N2DEN

namespace nxrt::nvn::n2den {
bool available() { return false; }
bool start(const StartDesc&, std::string* error) {
    if (error) *error = "this runtime was built without n2den's NVN-HLE (configure with NXRT_N2DEN_DIST)";
    return false;
}
void stop() {}
bool active() { return false; }
void resize(uint32_t, uint32_t) {}
void notify_cpu_write(uint64_t, uint64_t) {}
void set_overlay(gfx::Overlay*) {}
void set_splash_theme(const SplashTheme&) {}
bool set_setting(const char*, const char*) { return false; }
bool request_screenshot(const std::string&) { return false; }
std::string get_setting(const char*) { return {}; }
}  // namespace nxrt::nvn::n2den

#endif  // NXRT_HAVE_N2DEN
