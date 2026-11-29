// SPDX-License-Identifier: GPL-3.0-or-later
// The runtime's tools for NVN-HLE's debug server (nxrt/nvn_n2den.h "Debug server", embed.h): what an agent needs to drive and
// inspect a running recomp without a relaunch. The library adds screenshot / get_setting / set_setting / pipeline_builds itself.
//
//   status          program, guest frames presented, fps, process memory, input override and recording state
//   log_tail        the newest lines of the runtime log (optionally only those containing a substring)
//   input           hold buttons / sticks on player 1 for N guest frames, then release (blocks until done)
//   input_sequence  steps of input back to back, each for exactly its frames (an A/B-repeatable walk or camera pan)
//   record_start    record player 1's live pad every guest frame into an input trace (.nxin, nxrt/tt_inputfile.h)
//   record_stop     stop and write it
//   replay          play an input trace on player 1 (replaces the live pad) in the background; replay_status / replay_stop
//   read_memory     guest memory (a guest address is a host pointer) as hex, u32, u64 or f32
//   write_memory    write hex bytes into writable guest memory
//
// Frames are guest presents, counted from the library's on_guest_frame callback (frame_count()). Input goes in through a wrapping
// hid::InputSource, like the test tooling's (src/testtools/tt_hid.cpp); with the test tooling on, these input tools refuse (two
// wrappers would wrap each other).
#ifdef NXRT_HAVE_N2DEN

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <psapi.h>

#include "mini_json.h"
#include "nvnhle/embed.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/input_source.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_n2den.h"
#include "nxrt/tt.h"
#include "nxrt/tt_inputfile.h"

namespace nxrt::nvn::n2den::debug {

namespace {

using minijson::Value;
using minijson::quote;
using N2denNvnhle::DebugCall;
constexpr const char* kTag = "debugsrv";

// ---- frames ------------------------------------------------------------------------------------------------------------------

std::atomic<uint64_t> g_frames{0};

// ---- the input override ------------------------------------------------------------------------------------------------------

struct Pad {
    uint64_t buttons = 0;
    bool replace = false;           // replay: buttons and both sticks replace the live pad; otherwise buttons are added, given sticks replace
    bool has_left = false, has_right = false;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
};

std::mutex g_pad_mu;
bool g_pad_on = false;
Pad g_pad;

hid::NpadInput& target_pad(hid::InputSnapshot& s) {
    if (!s.npad[0].connected && s.npad[hid::kNpadSlotHandheld].connected) return s.npad[hid::kNpadSlotHandheld];
    return s.npad[0];
}

class DebugSource : public hid::InputSource {
public:
    std::shared_ptr<hid::InputSource> live;
    void poll(hid::InputSnapshot& out) override {
        if (std::shared_ptr<hid::InputSource> l = live) l->poll(out);
        Pad p;
        {
            std::lock_guard<std::mutex> lk(g_pad_mu);
            if (!g_pad_on) return;
            p = g_pad;
        }
        hid::NpadInput& n = target_pad(out);
        if (!n.connected) { n.connected = true; n.style = hid::NpadStyle::FullKey; }
        if (p.replace) {
            n.buttons = p.buttons;
            n.left.x = p.lx; n.left.y = p.ly; n.right.x = p.rx; n.right.y = p.ry;
            return;
        }
        n.buttons |= p.buttons;
        if (p.has_left) { n.left.x = p.lx; n.left.y = p.ly; }
        if (p.has_right) { n.right.x = p.rx; n.right.y = p.ry; }
    }
};

std::mutex g_src_mu;
std::shared_ptr<DebugSource> g_src;

// Wraps whatever source is current (again when the game's input layer replaced it). False with the test tooling on.
bool ensure_wrapped(std::string& err) {
    if (tt::enabled()) { err = "the test tooling ([test] / NXRT_TEST_*) owns the input; these tools are off"; return false; }
    std::lock_guard<std::mutex> lk(g_src_mu);
    if (!g_src) g_src = std::make_shared<DebugSource>();
    std::shared_ptr<hid::InputSource> cur = hid::input_source();
    if (cur.get() == g_src.get()) return true;
    g_src->live = cur;
    hid::set_input_source(g_src);
    return true;
}

void set_override(const Pad* p) {
    std::lock_guard<std::mutex> lk(g_pad_mu);
    g_pad_on = p != nullptr;
    if (p) g_pad = *p;
}

// The live pad of player 1 (what the player does, without our override).
tt::PadFrame sample_live() {
    std::shared_ptr<hid::InputSource> src;
    {
        std::lock_guard<std::mutex> lk(g_src_mu);
        std::shared_ptr<hid::InputSource> cur = hid::input_source();
        src = (g_src && cur.get() == g_src.get()) ? g_src->live : cur;
    }
    tt::PadFrame f;
    if (!src) return f;
    hid::InputSnapshot s;
    src->poll(s);
    const hid::NpadInput& n = target_pad(s);
    f.buttons = n.buttons;
    f.lx = static_cast<int16_t>(std::clamp(n.left.x, -32767, 32767));
    f.ly = static_cast<int16_t>(std::clamp(n.left.y, -32767, 32767));
    f.rx = static_cast<int16_t>(std::clamp(n.right.x, -32767, 32767));
    f.ry = static_cast<int16_t>(std::clamp(n.right.y, -32767, 32767));
    return f;
}

struct ButtonName { const char* name; hid::NpadButtonBit bit; };
constexpr ButtonName kButtons[] = {
    {"A", hid::kBtnA}, {"B", hid::kBtnB}, {"X", hid::kBtnX}, {"Y", hid::kBtnY}, {"L", hid::kBtnL}, {"R", hid::kBtnR},
    {"ZL", hid::kBtnZL}, {"ZR", hid::kBtnZR}, {"Plus", hid::kBtnPlus}, {"Minus", hid::kBtnMinus}, {"Up", hid::kBtnUp},
    {"Down", hid::kBtnDown}, {"Left", hid::kBtnLeft}, {"Right", hid::kBtnRight}, {"StickL", hid::kBtnStickL},
    {"StickR", hid::kBtnStickR},
};

bool parse_stick(const Value* v, int32_t& x, int32_t& y, std::string& err) {
    if (!v || v->kind != Value::Array || v->a.size() != 2 || v->a[0].kind != Value::Number || v->a[1].kind != Value::Number) {
        err = "a stick is [x, y] with numbers in -1..1";
        return false;
    }
    x = static_cast<int32_t>(std::clamp(v->a[0].n, -1.0, 1.0) * 32767.0);
    y = static_cast<int32_t>(std::clamp(v->a[1].n, -1.0, 1.0) * 32767.0);
    return true;
}

// One step: {"buttons":[..], "left_stick":[x,y], "right_stick":[x,y], "frames":n}.
bool parse_step(const Value& v, Pad& p, uint64_t& frames, std::string& err) {
    if (v.kind != Value::Object) { err = "a step is an object"; return false; }
    const double f = v.num("frames", 0);
    if (f < 1 || f > 36000) { err = "frames must be 1..36000"; return false; }
    frames = static_cast<uint64_t>(f);
    if (const Value* b = v.get("buttons")) {
        if (b->kind != Value::Array) { err = "buttons is a list of names"; return false; }
        for (const Value& name : b->a) {
            bool found = false;
            for (const ButtonName& bn : kButtons) {
                if (name.kind == Value::String && _stricmp(name.s.c_str(), bn.name) == 0) { p.buttons |= hid::btn(bn.bit); found = true; }
            }
            if (!found) { err = "unknown button " + (name.kind == Value::String ? name.s : std::string{"(not a string)"}); return false; }
        }
    }
    if (v.get("left_stick")) { if (!parse_stick(v.get("left_stick"), p.lx, p.ly, err)) return false; p.has_left = true; }
    if (v.get("right_stick")) { if (!parse_stick(v.get("right_stick"), p.rx, p.ry, err)) return false; p.has_right = true; }
    return true;
}

std::atomic<bool> g_replaying{false};
std::mutex g_input_mu;   // one input / input_sequence at a time

// Holds each step for its frames. Fails (and releases) when no frame comes for timeout_s or the client leaves.
bool run_steps(const std::vector<std::pair<Pad, uint64_t>>& steps, double timeout_s, const DebugCall& call, std::string& out) {
    std::string err;
    if (g_replaying.load()) { out = "a replay is running (replay_stop first)"; return false; }
    std::unique_lock<std::mutex> busy(g_input_mu, std::try_to_lock);
    if (!busy.owns_lock()) { out = "another input call is running"; return false; }
    if (!ensure_wrapped(err)) { out = err; return false; }
    const uint64_t first = g_frames.load();
    uint64_t frame = first;
    for (const auto& [pad, frames] : steps) {
        set_override(&pad);
        const uint64_t until = frame + frames;
        auto last_change = std::chrono::steady_clock::now();
        uint64_t seen = g_frames.load();
        while (seen < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const uint64_t now = g_frames.load();
            if (now != seen) { seen = now; last_change = std::chrono::steady_clock::now(); continue; }
            if (call.client_gone(call.ctx)) { set_override(nullptr); out = "the client left"; return false; }
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - last_change).count() > timeout_s) {
                set_override(nullptr);
                out = "no frame presented for " + std::to_string(static_cast<int>(timeout_s)) + " s (paused or loading?); input released";
                return false;
            }
            std::string e2;
            ensure_wrapped(e2);   // the game's input layer may have replaced the source
        }
        frame = until;
    }
    set_override(nullptr);
    out = "{\"frames\":" + std::to_string(frame - first) + ",\"steps\":" + std::to_string(steps.size()) + "}";
    return true;
}

// ---- recording and replay ------------------------------------------------------------------------------------------------------

std::mutex g_rec_mu;
std::thread g_rec_thread;
std::atomic<bool> g_recording{false};
std::string g_rec_path;
std::shared_ptr<tt::InputTrace> g_rec_trace;
uint64_t g_rec_start = 0;

std::thread g_replay_thread;
std::atomic<bool> g_replay_stop{false};
std::atomic<uint64_t> g_replay_frame{0}, g_replay_total{0};
std::string g_replay_path;
std::string g_replay_result;   // guarded by g_rec_mu

void join_threads() {
    g_recording.store(false);
    g_replay_stop.store(true);
    if (g_rec_thread.joinable()) g_rec_thread.join();
    if (g_replay_thread.joinable()) g_replay_thread.join();
}

std::string exe_dir() {
    char exe[MAX_PATH] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir(exe, n);
    const size_t slash = dir.find_last_of("\\/");
    return slash == std::string::npos ? std::string{"."} : dir.substr(0, slash);
}

std::string stamp() {
    SYSTEMTIME t;
    ::GetLocalTime(&t);
    char name[32];
    std::snprintf(name, sizeof name, "%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return name;
}

std::string default_record_path() {
    const std::string dir = exe_dir() + "/recordings";
    ::CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "/rec-" + stamp() + ".nxin";
}

std::string g_bundle_dir;   // set while an F1 bug recording runs (guarded by g_rec_mu)

// g_rec_mu held. Records player 1's live pad every guest frame until stop_recording_locked.
void start_recording_locked(const std::string& path) {
    if (g_rec_thread.joinable()) g_rec_thread.join();
    g_rec_path = path;
    g_rec_trace = std::make_shared<tt::InputTrace>();
    g_rec_start = g_frames.load();
    g_recording.store(true);
    std::shared_ptr<tt::InputTrace> trace = g_rec_trace;
    const uint64_t start = g_rec_start;
    g_rec_thread = std::thread([trace, start] {
        uint64_t seen = g_frames.load();
        trace->record(seen - start, sample_live());
        while (g_recording.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const uint64_t now = g_frames.load();
            if (now == seen) continue;
            seen = now;
            trace->record(now - start, sample_live());
        }
        trace->end_frame = g_frames.load() - start;
    });
    NXLOG_I(kTag, "recording player 1 into %s from frame %" PRIu64, g_rec_path.c_str(), g_rec_start);
}

// g_rec_mu held, a recording running. Stops and writes it.
bool stop_recording_locked(std::string& err) {
    g_recording.store(false);
    if (g_rec_thread.joinable()) g_rec_thread.join();
    if (!g_rec_trace->write(g_rec_path, &err)) return false;
    NXLOG_I(kTag, "recording %s written: %" PRIu64 " frames, %zu changes", g_rec_path.c_str(), g_rec_trace->end_frame, g_rec_trace->entries.size());
    return true;
}

void copy_into(const std::string& from, const std::string& dir, const char* name) {
    if (from.empty()) return;
    if (!::CopyFileA(from.c_str(), (dir + "\\" + name).c_str(), FALSE)) NXLOG_W(kTag, "bug report: could not copy %s", from.c_str());
}

// ---- memory ----------------------------------------------------------------------------------------------------------------------

bool parse_address(const Value& p, const char* key, uint64_t& out, std::string& err) {
    const Value* v = p.get(key);
    if (v && v->kind == Value::String) {
        char* end = nullptr;
        out = std::strtoull(v->s.c_str(), &end, 0);
        if (end && *end == '\0' && !v->s.empty()) return true;
    } else if (v && v->kind == Value::Number && v->n >= 0) {
        out = static_cast<uint64_t>(v->n);
        return true;
    }
    err = std::string{key} + " is a number or a \"0x...\" string";
    return false;
}

// [address, address + size) lies in guest memory with these permission bits (1 R, 2 W) on every page.
bool range_ok(uint64_t address, uint64_t size, uint32_t need, std::string& err) {
    uint64_t a = address;
    const uint64_t end = address + size;
    while (a < end) {
        const mem::VmInfo b = mem::vm_query(a);
        if (b.state == mem::kMemFree || b.state == mem::kMemInaccessible || b.state == mem::kMemIo || (b.perm & need) != need ||
            b.addr + b.size <= a) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "0x%" PRIx64 " is not %s guest memory", a, need & 2 ? "writable" : "readable");
            err = buf;
            return false;
        }
        if (b.state == mem::kMemHeap) {
            const uint64_t page = a & ~uint64_t{0xfff};
            if (mem::heap_rw_pages(page, 0x1000) != 1) { err = "heap page not committed"; return false; }
            a = page + 0x1000;
        } else {
            a = b.addr + b.size;
        }
    }
    return true;
}

// ---- the tools -------------------------------------------------------------------------------------------------------------------

using Fn = bool (*)(const Value& p, const DebugCall& call, std::string& out);

struct Entry {
    const char* name;
    const char* description;
    const char* schema;
    Fn fn;
};

bool t_status(const Value& p, const DebugCall&, std::string& out) {
    const double window_ms = std::clamp(p.num("fps_window_ms", 500), 0.0, 5000.0);
    const uint64_t f0 = g_frames.load();
    double fps = 0;
    if (window_ms > 0) {
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(window_ms)));
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        fps = static_cast<double>(g_frames.load() - f0) / s;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    ::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
    MEMORYSTATUSEX ms{sizeof ms};
    ::GlobalMemoryStatusEx(&ms);
    uint64_t pending = 0, done = 0;
    const bool builds = N2denNvnhle::GetPipelineBuilds(pending, done);
    char buf[640];
    std::snprintf(buf, sizeof buf,
                  "{\"frames\":%" PRIu64 ",\"fps\":%.1f,\"private_mb\":%" PRIu64 ",\"free_ram_mb\":%" PRIu64
                  ",\"pipelines_pending\":%" PRIu64 ",\"pipelines_done\":%" PRIu64
                  ",\"input_override\":%s,\"recording\":%s,\"replaying\":%s,\"test_tooling\":%s,\"log\":",
                  g_frames.load(), fps, static_cast<uint64_t>(pmc.PrivateUsage >> 20), static_cast<uint64_t>(ms.ullAvailPhys >> 20),
                  builds ? pending : 0, builds ? done : 0, g_pad_on ? "true" : "false", g_recording.load() ? "true" : "false",
                  g_replaying.load() ? "true" : "false", tt::enabled() ? "true" : "false");
    const N2denNvnhle::PipelineReadiness rd = N2denNvnhle::GetPipelineReadiness();
    char rbuf[256];
    std::snprintf(rbuf, sizeof rbuf,
                  ",\"pipeline_stalls\":%" PRIu64 ",\"pipeline_stall_ms_total\":%" PRIu64 ",\"pipeline_stall_now_ms\":%" PRIu64
                  ",\"draws_skipped_unbuilt\":%" PRIu64,
                  rd.stalls, rd.stall_us / 1000, rd.stall_active ? rd.stall_ms : uint64_t{0}, rd.skipped_draws);
    out = std::string{buf} + quote(log_path()) + ",\"upscaler\":" + quote(N2denNvnhle::GetSetting("nvn_upscaler")) + rbuf + "}";
    return true;
}

bool t_log_tail(const Value& p, const DebugCall&, std::string& out) {
    const size_t limit = static_cast<size_t>(std::clamp(p.num("limit", 100), 1.0, 2000.0));
    const std::string contains = p.str("contains");
    const char* path = log_path();
    if (!path || !*path) { out = "no log file is open"; return false; }
    log_flush();
    HANDLE h = ::CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { out = std::string{"cannot open "} + path; return false; }
    LARGE_INTEGER size{};
    ::GetFileSizeEx(h, &size);
    const int64_t want = contains.empty() ? 512 * 1024 : 8 * 1024 * 1024;
    const int64_t from = std::max<int64_t>(0, size.QuadPart - want);
    LARGE_INTEGER pos{};
    pos.QuadPart = from;
    ::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
    std::string text(static_cast<size_t>(size.QuadPart - from), '\0');
    DWORD got = 0;
    ::ReadFile(h, text.data(), static_cast<DWORD>(text.size()), &got, nullptr);
    ::CloseHandle(h);
    text.resize(got);
    std::vector<std::string> lines;
    size_t start = from > 0 ? text.find('\n') + 1 : 0;   // drop a partial first line
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && (contains.empty() || line.find(contains) != std::string::npos)) lines.push_back(std::move(line));
        start = nl + 1;
    }
    const size_t first = lines.size() > limit ? lines.size() - limit : 0;
    out = "{\"path\":" + quote(path) + ",\"lines\":[";
    for (size_t i = first; i < lines.size(); ++i) out += (i == first ? "" : ",") + quote(lines[i]);
    out += "]}";
    return true;
}

bool t_input(const Value& p, const DebugCall& call, std::string& out) {
    Pad pad;
    uint64_t frames = 0;
    if (!parse_step(p, pad, frames, out)) return false;
    return run_steps({{pad, frames}}, p.num("timeout_s", 10), call, out);
}

bool t_input_sequence(const Value& p, const DebugCall& call, std::string& out) {
    const Value* steps = p.get("steps");
    if (!steps || steps->kind != Value::Array || steps->a.empty() || steps->a.size() > 1000) { out = "steps: 1..1000 step objects"; return false; }
    std::vector<std::pair<Pad, uint64_t>> list;
    uint64_t total = 0;
    for (const Value& s : steps->a) {
        Pad pad;
        uint64_t frames = 0;
        if (!parse_step(s, pad, frames, out)) return false;
        total += frames;
        list.emplace_back(pad, frames);
    }
    if (total > 36000) { out = "at most 36000 frames in all"; return false; }
    return run_steps(list, p.num("timeout_s", 10), call, out);
}

bool t_record_start(const Value& p, const DebugCall&, std::string& out) {
    std::lock_guard<std::mutex> lk(g_rec_mu);
    if (g_recording.load()) { out = "already recording to " + g_rec_path; return false; }
    g_bundle_dir.clear();
    start_recording_locked(p.str("path").empty() ? default_record_path() : p.str("path"));
    out = "{\"path\":" + quote(g_rec_path) + ",\"start_frame\":" + std::to_string(g_rec_start) + "}";
    return true;
}

bool t_record_stop(const Value&, const DebugCall&, std::string& out) {
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(g_rec_mu);
        if (!g_recording.load()) { out = "not recording"; return false; }
        if (g_bundle_dir.empty()) {
            if (!stop_recording_locked(out)) return false;
            out = "{\"path\":" + quote(g_rec_path) + ",\"frames\":" + std::to_string(g_rec_trace->end_frame) +
                  ",\"changes\":" + std::to_string(g_rec_trace->entries.size()) + "}";
            return true;
        }
    }
    // an F1 bug recording: finish its whole report
    if (!bug_record_stop(dir)) { out = dir; return false; }
    out = "{\"bug_report\":" + quote(dir) + "}";
    return true;
}

bool t_bug_report(const Value& p, const DebugCall&, std::string& out) {
    const std::string action = p.str("action");
    std::string dir;
    bool ok;
    if (action == "start") ok = bug_record_start(dir);
    else if (action == "stop") ok = bug_record_stop(dir);
    else { out = "action: start or stop"; return false; }
    if (!ok) { out = dir; return false; }
    out = "{\"folder\":" + quote(dir) + "}";
    return true;
}

bool t_replay(const Value& p, const DebugCall&, std::string& out) {
    std::lock_guard<std::mutex> lk(g_rec_mu);
    if (g_replaying.load()) { out = "a replay is running"; return false; }
    if (g_replay_thread.joinable()) g_replay_thread.join();
    auto trace = std::make_shared<tt::InputTrace>();
    const std::string path = p.str("path");
    std::string err;
    if (path.empty() || !trace->read(path, &err)) { out = path.empty() ? "path is required" : err; return false; }
    uint64_t total = trace->end_frame;
    if (total == 0 && !trace->entries.empty()) total = trace->entries.back().frame + 1;
    if (total == 0) { out = "the trace is empty"; return false; }
    std::unique_lock<std::mutex> busy(g_input_mu, std::try_to_lock);
    if (!busy.owns_lock()) { out = "an input call is running"; return false; }
    if (!ensure_wrapped(err)) { out = err; return false; }
    busy.unlock();
    g_replay_path = path;
    g_replay_result.clear();
    g_replay_total.store(total);
    g_replay_frame.store(0);
    g_replay_stop.store(false);
    g_replaying.store(true);
    // rate_hz > 0: the trace frame follows real time (elapsed seconds x rate_hz) instead of the presented frames, so a
    // recording made at 60 fps plays at the same pace at any frame rate (a frame-rate change or a GPU-bound stretch
    // would otherwise slow it down or speed it up). The game step must follow real time too (it does with a frame-rate hook).
    const double rate_hz = std::clamp(p.num("rate_hz", 0), 0.0, 1000.0);
    g_replay_thread = std::thread([trace, total, rate_hz] {
        const uint64_t start = g_frames.load();
        const auto t_start = std::chrono::steady_clock::now();
        std::string result = "done";
        uint64_t seen = start - 1;
        auto last_change = std::chrono::steady_clock::now();
        while (!g_replay_stop.load()) {
            const uint64_t now = g_frames.load();
            if (now != seen) {
                seen = now;
                last_change = std::chrono::steady_clock::now();
                const uint64_t f = rate_hz > 0
                    ? static_cast<uint64_t>(std::chrono::duration<double>(last_change - t_start).count() * rate_hz)
                    : now - start;
                g_replay_frame.store(f);
                if (f >= total) break;
                const tt::PadFrame pf = trace->at(f);
                Pad pad;
                pad.replace = true;
                pad.buttons = pf.buttons;
                pad.lx = pf.lx; pad.ly = pf.ly; pad.rx = pf.rx; pad.ry = pf.ry;
                set_override(&pad);
                std::string e;
                ensure_wrapped(e);
            } else if (std::chrono::duration<double>(std::chrono::steady_clock::now() - last_change).count() > 30) {
                result = "stopped: no frame for 30 s";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (g_replay_stop.load()) result = "stopped";
        set_override(nullptr);
        {
            std::lock_guard<std::mutex> lk2(g_rec_mu);
            g_replay_result = result;
        }
        g_replaying.store(false);
        NXLOG_I(kTag, "replay %s at frame %" PRIu64 " of %" PRIu64, result.c_str(), g_replay_frame.load(), total);
    });
    NXLOG_I(kTag, "replaying %s (%" PRIu64 " frames)", path.c_str(), total);
    out = "{\"path\":" + quote(path) + ",\"frames\":" + std::to_string(total) + "}";
    return true;
}

bool t_replay_status(const Value&, const DebugCall&, std::string& out) {
    std::lock_guard<std::mutex> lk(g_rec_mu);
    out = "{\"replaying\":" + std::string{g_replaying.load() ? "true" : "false"} + ",\"path\":" + quote(g_replay_path) +
          ",\"frame\":" + std::to_string(g_replay_frame.load()) + ",\"frames\":" + std::to_string(g_replay_total.load()) +
          ",\"result\":" + quote(g_replay_result) + "}";
    return true;
}

bool t_replay_stop(const Value&, const DebugCall&, std::string& out) {
    g_replay_stop.store(true);
    if (g_replay_thread.joinable()) g_replay_thread.join();
    out = "{\"stopped\":true,\"frame\":" + std::to_string(g_replay_frame.load()) + "}";
    return true;
}

bool t_read_memory(const Value& p, const DebugCall&, std::string& out) {
    uint64_t address = 0;
    if (!parse_address(p, "address", address, out)) return false;
    const uint64_t size = static_cast<uint64_t>(std::clamp(p.num("size", 64), 1.0, 65536.0));
    if (!range_ok(address, size, 1, out)) return false;
    const std::string as = p.str("as", "hex");
    const auto* b = reinterpret_cast<const uint8_t*>(address);
    std::string v;
    char buf[48];
    if (as == "hex") {
        v.reserve(size * 2 + 2);
        v += '"';
        for (uint64_t i = 0; i < size; ++i) { std::snprintf(buf, sizeof buf, "%02x", b[i]); v += buf; }
        v += '"';
    } else {
        const size_t w = as == "u64" ? 8 : 4;
        if (as != "u32" && as != "u64" && as != "f32") { out = "as: hex, u32, u64 or f32"; return false; }
        v += '[';
        for (uint64_t i = 0; i + w <= size; i += w) {
            if (i) v += ',';
            if (as == "u64") { uint64_t x; std::memcpy(&x, b + i, 8); std::snprintf(buf, sizeof buf, "\"0x%" PRIx64 "\"", x); }
            else if (as == "u32") { uint32_t x; std::memcpy(&x, b + i, 4); std::snprintf(buf, sizeof buf, "%u", x); }
            else { float x; std::memcpy(&x, b + i, 4); std::snprintf(buf, sizeof buf, "%.9g", std::isfinite(x) ? x : 0.0f); }
            v += buf;
        }
        v += ']';
    }
    std::snprintf(buf, sizeof buf, "\"0x%" PRIx64 "\"", address);
    out = std::string{"{\"address\":"} + buf + ",\"size\":" + std::to_string(size) + ",\"" + as + "\":" + v + "}";
    return true;
}

bool t_write_memory(const Value& p, const DebugCall&, std::string& out) {
    uint64_t address = 0;
    if (!parse_address(p, "address", address, out)) return false;
    const std::string hex = p.str("hex");
    if (hex.empty() || hex.size() % 2 || hex.size() > 8192) { out = "hex: an even number of hex digits, at most 4096 bytes"; return false; }
    std::vector<uint8_t> bytes(hex.size() / 2);
    for (size_t i = 0; i < bytes.size(); ++i) {
        char two[3] = {hex[2 * i], hex[2 * i + 1], 0};
        char* end = nullptr;
        bytes[i] = static_cast<uint8_t>(std::strtoul(two, &end, 16));
        if (end != two + 2) { out = "hex has a non-hex digit"; return false; }
    }
    if (!range_ok(address, bytes.size(), 3, out)) return false;
    std::memcpy(reinterpret_cast<void*>(address), bytes.data(), bytes.size());
    NXLOG_I(kTag, "wrote %zu bytes at 0x%" PRIx64, bytes.size(), address);
    out = "{\"written\":" + std::to_string(bytes.size()) + "}";
    return true;
}

bool t_prof_label(const Value& p, const DebugCall&, std::string& out) {
    // The sampling profiler ([prof] sample_hz) files every later sample under this label (first field of each folded stack).
    const std::string label = p.str("label");
    prof_sampler_label(label.c_str());
    NXLOG_I(kTag, "profiler label: %s", label.c_str());
    out = "{\"label\":" + quote(label) + "}";
    return true;
}

#define STEP_PROPS                                                                                                                    \
    "\"buttons\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"A\",\"B\",\"X\",\"Y\",\"L\",\"R\",\"ZL\",\"ZR\",\"Plus\","    \
    "\"Minus\",\"Up\",\"Down\",\"Left\",\"Right\",\"StickL\",\"StickR\"]}},"                                                              \
    "\"left_stick\":{\"type\":\"array\",\"items\":{\"type\":\"number\",\"minimum\":-1,\"maximum\":1},\"minItems\":2,\"maxItems\":2,"      \
    "\"description\":\"[x, y], up is +y\"},"                                                                                              \
    "\"right_stick\":{\"type\":\"array\",\"items\":{\"type\":\"number\",\"minimum\":-1,\"maximum\":1},\"minItems\":2,\"maxItems\":2},"    \
    "\"frames\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":36000}"

const Entry kTools[] = {
    {"status", "Guest frames presented, fps over fps_window_ms (default 500), process private memory and free RAM in MB, background "
               "pipeline builds, upscaler, log path, and whether an input override, recording or replay is active.",
     R"({"type":"object","properties":{"fps_window_ms":{"type":"integer","minimum":0,"maximum":5000}}})", t_status},
    {"log_tail", "The newest 'limit' lines (default 100) of the runtime log; 'contains' keeps lines with that substring (searches the last 8 MB).",
     R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":2000},"contains":{"type":"string"}}})", t_log_tail},
    {"input", "Holds buttons and sticks on player 1 for 'frames' guest frames from now, then releases; returns when done. Buttons are "
              "added to the player's own; a given stick replaces theirs. Fails and releases when no frame comes for timeout_s (default 10).",
     "{\"type\":\"object\",\"properties\":{" STEP_PROPS ",\"timeout_s\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":120}},\"required\":[\"frames\"]}",
     t_input},
    {"input_sequence", "Runs input steps back to back, each for exactly its 'frames' guest frames, so a walk or camera pan replays the "
                       "same way for an A/B test. At most 1000 steps and 36000 frames.",
     "{\"type\":\"object\",\"properties\":{\"steps\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":1000,\"items\":{\"type\":\"object\","
     "\"properties\":{" STEP_PROPS "},\"required\":[\"frames\"]}},\"timeout_s\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":120}},"
     "\"required\":[\"steps\"]}",
     t_input_sequence},
    {"record_start", "Starts recording player 1's live controller every guest frame into an input trace (.nxin). Default path: "
                     "recordings\\rec-<date>-<time>.nxin beside the executable.",
     R"({"type":"object","properties":{"path":{"type":"string"}}})", t_record_start},
    {"record_stop", "Stops the recording and writes it; returns its path, frame count and number of input changes.",
     R"({"type":"object","properties":{}})", t_record_stop},
    {"bug_report", "The F1 menu's bug report: action start records player 1's controller with a start picture; action stop writes the "
                   "folder (input.nxin, start/end pictures, log, settings, README) under work/reports in the game folder (the launcher's About page opens it).",
     R"({"type":"object","properties":{"action":{"type":"string","enum":["start","stop"]}},"required":["action"]})", t_bug_report},
    {"replay", "Plays an input trace (.nxin) on player 1 from the next frame, in the background, replacing the live controller. "
               "Start it from the same point the recording started (same menu, save and settings) or the game drifts. Check with "
               "replay_status; screenshot and status work meanwhile.",
     R"({"type":"object","properties":{"path":{"type":"string"},"rate_hz":{"type":"number","description":"0 (default): one trace frame per presented frame. >0: the trace frame follows real time at this rate (60 plays a 60 fps recording at the same pace at any frame rate)."}},"required":["path"]})", t_replay},
    {"replay_status", "Whether a replay runs, its frame of the total and how the last one ended.", R"({"type":"object","properties":{}})",
     t_replay_status},
    {"replay_stop", "Stops a running replay and releases the controller.", R"({"type":"object","properties":{}})", t_replay_stop},
    {"read_memory", "Reads guest memory (guest address = host address; main is usually at 0x7100000000). 'as': hex (default), u32, u64 or f32. At most 64 KB.",
     R"({"type":"object","properties":{"address":{"type":"string","description":"0x... or a number"},"size":{"type":"integer","minimum":1,"maximum":65536},"as":{"type":"string","enum":["hex","u32","u64","f32"]}},"required":["address"]})",
     t_read_memory},
    {"prof_label", "Labels the sampling profiler's following samples (start the game with NXRT_PROF_SAMPLE_HZ, e.g. 200, and NXRT_PROF_SAMPLE_OUT): "
                   "each folded stack starts with the label, so a walk can be told from the boot.",
     R"({"type":"object","properties":{"label":{"type":"string"}},"required":["label"]})", t_prof_label},
    {"write_memory", "Writes hex bytes into writable guest memory (at most 4096 bytes). Changes the running game: use with care.",
     R"({"type":"object","properties":{"address":{"type":"string"},"hex":{"type":"string"}},"required":["address","hex"]})",
     t_write_memory},
};

void run_entry(void* user, const char* params_json, const DebugCall& call) {
    const Entry& e = *static_cast<const Entry*>(user);
    Value p;
    std::string out;
    if (!minijson::parse(params_json ? params_json : "{}", p, &out) || p.kind != Value::Object) {
        call.reply(call.ctx, out.empty() ? "params is not an object" : out.c_str(), false);
        return;
    }
    const bool ok = e.fn(p, call, out);
    call.reply(call.ctx, out.c_str(), ok);
}

// Game tools (register_debug_tool) go through this.
struct GameTool {
    DebugToolFn fn;
    void* user;
};

void run_game_tool(void* user, const char* params_json, const DebugCall& call) {
    const GameTool& g = *static_cast<const GameTool*>(user);
    std::string out;
    const bool ok = g.fn(g.user, params_json ? params_json : "{}", out);
    call.reply(call.ctx, out.c_str(), ok);
}

}  // namespace

void on_guest_frame() { g_frames.fetch_add(1, std::memory_order_relaxed); }

void maybe_start() {
    const std::string endpoint = config_get_str("debug", "server", "");
    if (endpoint.empty()) return;
    for (const Entry& e : kTools) N2denNvnhle::RegisterDebugTool(e.name, e.description, e.schema, &run_entry, const_cast<Entry*>(&e));
    std::string err;
    if (!N2denNvnhle::StartDebugServer(endpoint.c_str(), &err)) {
        NXLOG_E(kTag, "debug server not started on %s: %s", endpoint.c_str(), err.c_str());
        return;
    }
    NXLOG_I(kTag, "debug server on port %u (MCP adapter: tools/nvnhle/debug_mcp.py --server 127.0.0.1:%u)", N2denNvnhle::DebugServerPort(),
            N2denNvnhle::DebugServerPort());
}

void stop() {
    N2denNvnhle::StopDebugServer();
    set_override(nullptr);
    {
        std::lock_guard<std::mutex> lk(g_rec_mu);
        if (g_recording.load() && g_rec_trace) {
            g_recording.store(false);
            if (g_rec_thread.joinable()) g_rec_thread.join();
            std::string err;
            g_rec_trace->write(g_rec_path, &err);   // keep what was recorded when the game closes mid-recording
        }
    }
    join_threads();
}

}  // namespace nxrt::nvn::n2den::debug

namespace nxrt::nvn::n2den {

bool bug_recording_active() {
    std::lock_guard<std::mutex> lk(debug::g_rec_mu);
    return debug::g_recording.load() && !debug::g_bundle_dir.empty();
}

uint64_t bug_recording_frames() {
    std::lock_guard<std::mutex> lk(debug::g_rec_mu);
    return debug::g_recording.load() ? debug::g_frames.load() - debug::g_rec_start : 0;
}

bool bug_record_start(std::string& out) {
    std::lock_guard<std::mutex> lk(debug::g_rec_mu);
    if (debug::g_recording.load()) { out = "already recording"; return false; }
    // work/reports in the game folder: where the launcher's About > reports folder button looks (report.py's zips too)
    std::string dir = debug::exe_dir() + "/work";
    ::CreateDirectoryA(dir.c_str(), nullptr);
    dir += "/reports";
    ::CreateDirectoryA(dir.c_str(), nullptr);
    dir += "/bug-" + debug::stamp();
    if (!::CreateDirectoryA(dir.c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) { out = "cannot create " + dir; return false; }
    debug::g_bundle_dir = dir;
    debug::start_recording_locked(dir + "/input.nxin");
    request_screenshot(dir + "/start.png");
    out = dir;
    return true;
}

bool bug_record_stop(std::string& out) {
    std::string dir;
    uint64_t frames = 0, start = 0;
    size_t changes = 0;
    {
        std::lock_guard<std::mutex> lk(debug::g_rec_mu);
        if (!debug::g_recording.load() || debug::g_bundle_dir.empty()) { out = "no bug recording is running"; return false; }
        dir = debug::g_bundle_dir;
        debug::g_bundle_dir.clear();
        if (!debug::stop_recording_locked(out)) return false;
        frames = debug::g_rec_trace->end_frame;
        changes = debug::g_rec_trace->entries.size();
        start = debug::g_rec_start;
    }
    request_screenshot(dir + "/end.png");
    log_flush();
    if (const char* lp = log_path(); lp && *lp) debug::copy_into(lp, dir, "log.txt");
    debug::copy_into(config_file_path(), dir, "nxrt.ini");
    debug::copy_into(config_get_str("play", "controls", "controls.ini"), dir, "controls.ini");
    const std::string build = debug::exe_dir() + "/build.json";
    if (::GetFileAttributesA(build.c_str()) != INVALID_FILE_ATTRIBUTES) debug::copy_into(build, dir, "build.json");
    {
        std::string info = "{\n \"frames\": " + std::to_string(frames) + ",\n \"input_changes\": " + std::to_string(changes) +
                           ",\n \"start_frame\": " + std::to_string(start) + ",\n \"created\": " + minijson::quote(debug::stamp());
        for (const char* key : {"nvn_upscaler", "scaling_filter", "use_vsync", "resolution_setup"}) {
            info += ",\n " + minijson::quote(key) + ": " + minijson::quote(get_setting(key));
        }
        info += "\n}\n";
        if (std::FILE* f = std::fopen((dir + "/info.json").c_str(), "wb")) { std::fwrite(info.data(), 1, info.size(), f); std::fclose(f); }
    }
    {
        const char* readme =
            "Bug report from the F1 menu.\n\n"
            "input.nxin   player 1's controller, every frame from Record to Stop (text, nxrt/tt_inputfile.h)\n"
            "start.png    the picture when recording started: replay from this same point\n"
            "end.png      the picture when recording stopped\n"
            "log.txt      the game's log up to Stop\n"
            "nxrt.ini, controls.ini, build.json, info.json   settings and build at the time\n\n"
            "To reproduce: start the game with NXRT_DEBUG_SERVER=127.0.0.1:6546, go to the point in start.png with the same\n"
            "save and settings, then call the debug server's replay tool with this folder's input.nxin\n"
            "(MCP adapter: tools/nvnhle/debug_mcp.py in the NVN-HLE repo).\n";
        if (std::FILE* f = std::fopen((dir + "/README.txt").c_str(), "wb")) { std::fputs(readme, f); std::fclose(f); }
    }
    NXLOG_I("debugsrv", "bug report written: %s (%" PRIu64 " frames)", dir.c_str(), frames);
    out = dir;
    return true;
}

void register_debug_tool(const char* name, const char* description, const char* input_schema_json, DebugToolFn fn, void* user) {
    if (!name || !fn) return;
    auto* g = new debug::GameTool{fn, user};   // lives as long as the process (the registry keeps the pointer)
    N2denNvnhle::RegisterDebugTool(name, description, input_schema_json, &debug::run_game_tool, g);
}
}  // namespace nxrt::nvn::n2den

#else  // NXRT_HAVE_N2DEN

#include "nxrt/nvn_n2den.h"
namespace nxrt::nvn::n2den {
void register_debug_tool(const char*, const char*, const char*, DebugToolFn, void*) {}
bool bug_recording_active() { return false; }
uint64_t bug_recording_frames() { return 0; }
bool bug_record_start(std::string& out) { out = "built without NVN-HLE"; return false; }
bool bug_record_stop(std::string& out) { out = "built without NVN-HLE"; return false; }
}  // namespace nxrt::nvn::n2den

#endif  // NXRT_HAVE_N2DEN
