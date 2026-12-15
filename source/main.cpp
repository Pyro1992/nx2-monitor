// NX2 Monitor: a system monitor overlay for Switch 2 (kaiHEN + Ultrahand's nx-ovlloader).
//
// It shows what any process with system services can read, for whatever game runs:
// clocks (clkrst), CPU load per core (idle ticks), temperatures (ts), fan, battery (psm),
// handheld/TV and the running title. Each value is read
// best-effort: a service the overlay cannot reach shows "-" and is not asked again.
// FPS and frame times are not here: they can only be measured inside the game.
//
// The overlay runs in nx-ovlloader's process, which kaiHEN starts under a policy that
// allows only syscalls 0x01-0x29, 0x34-0x35, 0x40-0x45 and 0x51-0x52: any other one
// (svcGetSystemInfo, 0x6F, for the RAM pools) ends the loader with every overlay.
// sdmc:/kaihen/nx2-monitor.log has a line before each service is first used.

#define TESLA_INIT_IMPL
#include <ultra.hpp>
#include <tesla.hpp>
#include <exception_wrap.hpp>
#include <kaihen.h>

#include "../fpsmod/source/nx2fps_block.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

void logLine(const char* fmt, ...) {
    FILE* f = std::fopen("sdmc:/kaihen/nx2-monitor.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

// ---------------------------------------------------------------- CPU load per core

constexpr int kMaxCores = 8;
constexpr u64 kSampleNs = 1'000'000'000ULL;

struct CoreSampler {
    Thread thread{};
    bool running = false;
    int core = 0;
    std::atomic<int> loadPermille{-1};  // -1: unknown
};

CoreSampler g_cores[kMaxCores];
std::atomic<bool> g_stopCores{false};
int g_coreCount = 0;

void coreThread(void* arg) {
    auto* c = static_cast<CoreSampler*>(arg);
    const u64 freq = armGetSystemTickFreq();
    while (!g_stopCores.load(std::memory_order_relaxed)) {
        u64 idle0 = 0, idle1 = 0;
        // subtype -1: the core this thread runs on (the kernel accepts no other core)
        if (R_FAILED(svcGetInfo(&idle0, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX))) {
            c->loadPermille = -1;
            return;
        }
        const u64 t0 = armGetSystemTick();
        // short sleeps, so that the overlay closes without waiting a whole second
        for (int i = 0; i < 10 && !g_stopCores.load(std::memory_order_relaxed); ++i)
            svcSleepThread(kSampleNs / 10);
        if (R_FAILED(svcGetInfo(&idle1, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX))) {
            c->loadPermille = -1;
            return;
        }
        const u64 dt = armGetSystemTick() - t0;
        if (dt == 0 || freq == 0) continue;
        const u64 idle = idle1 - idle0;
        long busy = 1000 - static_cast<long>(idle * 1000 / dt);
        if (busy < 0) busy = 0;
        if (busy > 1000) busy = 1000;
        c->loadPermille = static_cast<int>(busy);
    }
}

void startCoreSamplers() {
    u64 mask = 0;
    if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) mask = 0;
    logLine("core mask 0x%016lx", mask);
    s32 prio = 0x2C;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_stopCores = false;
    g_coreCount = 0;
    for (int core = 0; core < kMaxCores; ++core) {
        if (!(mask & (1ULL << core))) continue;
        CoreSampler& c = g_cores[g_coreCount];
        c.core = core;
        c.loadPermille = -1;
        if (R_SUCCEEDED(threadCreate(&c.thread, coreThread, &c, nullptr, 0x2000, prio, core)) &&
            R_SUCCEEDED(threadStart(&c.thread))) {
            c.running = true;
            ++g_coreCount;
        } else {
            threadClose(&c.thread);
        }
    }
}

void stopCoreSamplers() {
    g_stopCores = true;
    for (int i = 0; i < g_coreCount; ++i) {
        if (!g_cores[i].running) continue;
        threadWaitForExit(&g_cores[i].thread);
        threadClose(&g_cores[i].thread);
        g_cores[i].running = false;
    }
    g_coreCount = 0;
}

// ---------------------------------------------------------------- the other values

bool g_clkOk = true, g_clkInit = false;
bool g_fanOk = true, g_fanInit = false;
FanController g_fan{};

struct Stats {
    bool docked = false;
    std::string titleId;
    bool clocks = false;
    u32 cpuMHz = 0, gpuMHz = 0, emcMHz = 0;
    bool soc = false, pcb = false;
    float socC = 0.f, pcbC = 0.f;
    bool fan = false;
    float fanLevel = 0.f;
    bool battery = false;
    u32 batteryPct = 0;
    bool charging = false;
    // the frame rate, from the in-game module (fpsmod)
    enum class Fps { NoGame, NoProcess, NoModule, Waiting, Ok } fps = Fps::NoGame;
    float fpsValue = 0.f;
    float frameMs = 0.f, frameMaxMs = 0.f;
    u32 fpsStatus = 0;
    u32 fpsStage = 0, fpsModules = 0, fpsPatched = 0, fpsBoot = 0, fpsGpa = 0;
};

Stats g_stats;

// ---------------------------------------------------------------- frame rate
//
// The in-game module keeps an Nx2FpsBlock at the start of its read-write data. RO's
// ro:dmnt gives the game's process handle (while RO holds it: kaiHEN's attach, or this
// module in its place) and reads the game's code and data. The handle keeps the
// game's memory allocated after it exits, so it is closed as soon as the game changes
// and when the overlay closes.

struct FpsReader {
    Service ro{};
    bool roOpen = false;
    u64 pid = 0;
    Handle proc = INVALID_HANDLE;
    u64 block = 0;
    u64 retryAt = 0;          // tick of the next attempt after a failure
    Stats::Fps lastFail = Stats::Fps::NoGame;
    u64 lastFrames = 0;
    u64 lastFramesTick = 0;
};

FpsReader g_fps;

void fpsDropProcess() {
    if (g_fps.proc != INVALID_HANDLE) svcCloseHandle(g_fps.proc);
    g_fps.proc = INVALID_HANDLE;
    g_fps.block = 0;
    g_fps.pid = 0;
    g_fps.lastFrames = 0;
    g_fps.lastFramesTick = 0;
}

void fpsClose() {
    fpsDropProcess();
    if (g_fps.roOpen) serviceClose(&g_fps.ro);
    g_fps.roOpen = false;
}

char g_scanInfo[64] = "";   // what the last search saw, shown with "Modul fehlt"

u64 findBlock(Handle proc) {
    // Every readable region is looked at (not only CodeMutable): RO reads code and data,
    // and refuses the rest, which costs one request each.
    // The heap (thousands of regions in some games: OoT's lies before its code), the alias
    // and the stack regions hold no module: each is passed in one step.
    struct { u64 start, end; } skip[3] = {};
    const u32 kinds[3][2] = {{InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
                             {InfoType_AliasRegionAddress, InfoType_AliasRegionSize},
                             {InfoType_StackRegionAddress, InfoType_StackRegionSize}};
    for (int i = 0; i < 3; i++) {
        u64 a = 0, sz = 0;
        if (R_SUCCEEDED(svcGetInfo(&a, kinds[i][0], proc, 0)) && R_SUCCEEDED(svcGetInfo(&sz, kinds[i][1], proc, 0)))
            skip[i] = {a, a + sz};
    }
    logLine("fps: heap 0x%lx-0x%lx alias 0x%lx-0x%lx stack 0x%lx-0x%lx", skip[0].start, skip[0].end,
            skip[1].start, skip[1].end, skip[2].start, skip[2].end);
    u64 addr = 0;
    int regions = 0, code = 0, read = 0;
    int types[32] = {};
    for (int guard = 0; guard < 4096; guard++) {
        bool jumped = false;
        for (const auto& r : skip)
            if (r.end > r.start && addr >= r.start && addr < r.end) {
                addr = r.end;
                jumped = true;
            }
        if (jumped && addr == 0) break;
        MemoryInfo mi{};
        if (R_FAILED(kaihenQueryApplicationMemory(&g_fps.ro, proc, addr, &mi))) break;
        regions++;
        if ((mi.type & 0xff) < 32 && (mi.perm & Perm_R)) types[mi.type & 0xff]++;
        if ((mi.perm & Perm_R) && mi.size >= sizeof(Nx2FpsBlock) && mi.type != MemType_Unmapped) {
            if (mi.type == MemType_CodeStatic || mi.type == MemType_CodeMutable) code++;
            char magic[8];
            const Result rrc = kaihenReadApplicationMemory(&g_fps.ro, proc, mi.addr, magic, sizeof(magic));
            if (R_FAILED(rrc) && (mi.type == MemType_CodeStatic || mi.type == MemType_CodeMutable) && code <= 3)
                logLine("fps: read 0x%lx (type %u perm %u size 0x%lx): rc=0x%x", mi.addr, mi.type, mi.perm, mi.size, rrc);
            if (R_SUCCEEDED(rrc) && code <= 40 && mi.type == MemType_CodeMutable)
                logLine("fps: 0x%lx type %u perm %u size 0x%lx: %02x%02x%02x%02x%02x%02x%02x%02x", mi.addr, mi.type,
                        mi.perm, mi.size, (u8)magic[0], (u8)magic[1], (u8)magic[2], (u8)magic[3], (u8)magic[4],
                        (u8)magic[5], (u8)magic[6], (u8)magic[7]);
            if (R_SUCCEEDED(rrc)) {
                read++;
                if (std::memcmp(magic, NX2FPS_MAGIC, sizeof(magic)) == 0) {
                    logLine("fps: block at 0x%lx, type %u perm %u (%d regions looked at)", mi.addr,
                            mi.type, mi.perm, regions);
                    g_scanInfo[0] = 0;
                    return mi.addr;
                }
            }
        }
        const u64 next = mi.addr + mi.size;
        if (next <= addr || next == 0) break;
        addr = next;
    }
    std::snprintf(g_scanInfo, sizeof(g_scanInfo), "%d Ber., %d Code, %d gelesen", regions, code, read);
    char t[160];
    int n = 0;
    for (int i = 0; i < 32 && n < (int)sizeof(t) - 12; i++)
        if (types[i]) n += std::snprintf(t + n, sizeof(t) - n, " %d:%d", i, types[i]);
    logLine("fps: no block (%d regions, %d code, %d read; readable types%s)", regions, code, read, t);
    return 0;
}

void readFps(Stats& s) {
    const u64 now = armGetSystemTick();
    const u64 freq = armGetSystemTickFreq();
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) {
        if (g_fps.pid) fpsDropProcess();
        s.fps = Stats::Fps::NoGame;
        return;
    }
    if (pid != g_fps.pid) {
        fpsDropProcess();
        g_fps.pid = pid;
        g_fps.retryAt = 0;
    }
    if (g_fps.block == 0) {
        if (now < g_fps.retryAt) {
            s.fps = g_fps.lastFail;
            return;
        }
        g_fps.retryAt = now + 3 * freq;
        if (!g_fps.roOpen) {
            const Result rc = kaihenOpenProcessMemoryService(&g_fps.ro);
            logLine("fps: ro:dmnt rc=0x%x", rc);
            if (R_FAILED(rc)) {
                s.fps = g_fps.lastFail = Stats::Fps::NoProcess;
                return;
            }
            g_fps.roOpen = true;
        }
        if (g_fps.proc == INVALID_HANDLE) {
            const Result rc = kaihenGetApplicationProcess(&g_fps.ro, pid, &g_fps.proc);
            if (R_FAILED(rc)) {
                logLine("fps: process %lu: rc=0x%x", pid, rc);
                g_fps.proc = INVALID_HANDLE;
                s.fps = g_fps.lastFail = Stats::Fps::NoProcess;
                return;
            }
        }
        g_fps.block = findBlock(g_fps.proc);
        if (g_fps.block == 0) {
            s.fps = g_fps.lastFail = Stats::Fps::NoModule;
            return;
        }
    }
    Nx2FpsBlock b{};
    if (R_FAILED(kaihenReadApplicationMemory(&g_fps.ro, g_fps.proc, g_fps.block, &b, sizeof(b))) ||
        std::memcmp(b.magic, NX2FPS_MAGIC, sizeof(b.magic)) != 0) {
        fpsDropProcess();
        s.fps = Stats::Fps::NoModule;
        return;
    }
    s.fpsStatus = b.status;
    s.fpsStage = b.stage;
    s.fpsModules = b.modules;
    s.fpsPatched = b.patched_slots;
    s.fpsBoot = b.bootstrap_calls;
    s.fpsGpa = b.gpa_calls;
    {
        static u32 last[6] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
        const u32 now6[6] = {b.status, b.stage, b.modules, b.patched_slots, b.bootstrap_calls, b.gpa_calls};
        if (std::memcmp(last, now6, sizeof(last)) != 0) {
            std::memcpy(last, now6, sizeof(last));
            logLine("fps: block status 0x%02x stage %u modules %u patched %u bootstrap %u gpa %u frames %lu",
                b.status, b.stage, b.modules, b.patched_slots, b.bootstrap_calls, b.gpa_calls, b.frames);
            logLine("fps: bootstrap defined in %u module(s), first: module %u +0x%lx; %u slot(s)",
                b.def_count, b.def_module, b.def_offset, b.slot_count);
            for (u32 i = 0; i < b.slot_used && i < 8; i++) {
                const Nx2FpsSlot& e = b.slots[i];
                logLine("fps:  slot %u: module %u +0x%x type %u addend %ld flags 0x%02x -> module %d +0x%lx", i,
                    e.module, e.offset, e.type, (long)e.addend, e.flags,
                    e.value_module == 0xff ? -1 : (int)e.value_module, e.value_offset);
            }
        }
    }
    if (!(b.status & NX2FPS_PRESENTING)) {
        s.fps = Stats::Fps::Waiting;
        return;
    }
    s.fps = Stats::Fps::Ok;
    // no present for a second: the game shows nothing new (paused, loading, HOME)
    if (b.frames != g_fps.lastFrames) {
        g_fps.lastFrames = b.frames;
        g_fps.lastFramesTick = now;
    }
    if (g_fps.lastFramesTick && now - g_fps.lastFramesTick > freq) {
        s.fpsValue = 0.f;
        return;
    }
    s.fpsValue = b.fps_x100 / 100.f;
    s.frameMs = b.frametime_us / 1000.f;
    s.frameMaxMs = b.frametime_max_us / 1000.f;
}

void readClocks(Stats& s) {
    if (!g_clkOk) return;
    if (!g_clkInit) {
        g_clkInit = true;
        logLine("clkrst: init");
        const Result rc = clkrstInitialize();
        logLine("clkrst: rc=0x%x", rc);
        g_clkOk = R_SUCCEEDED(rc);
        if (!g_clkOk) return;
    }
    const struct { PcvModuleId id; u32* out; } mods[] = {
        {PcvModuleId_CpuBus, &s.cpuMHz}, {PcvModuleId_GPU, &s.gpuMHz}, {PcvModuleId_EMC, &s.emcMHz}};
    for (const auto& m : mods) {
        ClkrstSession ses{};
        if (R_SUCCEEDED(clkrstOpenSession(&ses, m.id, 3))) {
            u32 hz = 0;
            if (R_SUCCEEDED(clkrstGetClockRate(&ses, &hz))) {
                *m.out = hz / 1000000u;
                s.clocks = true;
            }
            clkrstCloseSession(&ses);
        }
    }
    if (!s.clocks) {
        clkrstExit();
        g_clkOk = false;
    }
}

void readFan(Stats& s) {
    if (!g_fanOk) return;
    if (!g_fanInit) {
        g_fanInit = true;
        logLine("fan: init");
        const Result rc = fanInitialize();
        logLine("fan: rc=0x%x", rc);
        g_fanOk = R_SUCCEEDED(rc);
        if (g_fanOk && R_FAILED(fanOpenController(&g_fan, 0x3D000001))) {
            fanExit();
            g_fanOk = false;
        }
        if (!g_fanOk) return;
    }
    float lvl = 0.f;
    if (R_SUCCEEDED(fanControllerGetRotationSpeedLevel(&g_fan, &lvl))) {
        s.fanLevel = lvl;
        s.fan = true;
    }
}

void refresh() {
    Stats s;
    s.docked = ult::consoleIsDocked();
    s.titleId = ult::getTitleIdAsString();
    readClocks(s);
    s.soc = R_SUCCEEDED(ult::ReadSocTemperature(&s.socC, false));
    s.pcb = R_SUCCEEDED(ult::ReadPcbTemperature(&s.pcbC, false));
    readFan(s);
    s.battery = ult::powerGetDetails(&s.batteryPct, &s.charging);
    readFps(s);
    g_stats = std::move(s);
}

void closeServices() {
    stopCoreSamplers();
    fpsClose();
    if (g_fanInit && g_fanOk) {
        fanControllerClose(&g_fan);
        fanExit();
    }
    if (g_clkInit && g_clkOk) clkrstExit();
    g_fanInit = g_clkInit = false;
    g_fanOk = g_clkOk = true;
}

// ---------------------------------------------------------------- drawing

std::string fmt(const char* f, auto... args) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), f, args...);
    return buf;
}

tsl::Color loadColor(int permille) {
    if (permille >= 900) return tsl::Color(0xF, 0x4, 0x4, 0xF);
    if (permille >= 600) return tsl::Color(0xF, 0xC, 0x3, 0xF);
    return tsl::Color(0x4, 0xE, 0x6, 0xF);
}

tsl::Color tempColor(float c) {
    if (c >= 80.f) return tsl::Color(0xF, 0x4, 0x4, 0xF);
    if (c >= 65.f) return tsl::Color(0xF, 0xC, 0x3, 0xF);
    return tsl::defaultTextColor;
}

/// The frame rate as text: the value, or why there is none
std::string fpsText(const Stats& s) {
    switch (s.fps) {
        case Stats::Fps::NoGame: return "kein Spiel";
        case Stats::Fps::NoProcess: return "kein Zugriff (attach?)";
        case Stats::Fps::NoModule: return g_scanInfo[0] ? fmt("Modul fehlt (%s)", g_scanInfo) : "Modul fehlt";
        case Stats::Fps::Waiting: return fmt("S%u %02x M%u P%u B%u G%u", s.fpsStage, s.fpsStatus, s.fpsModules,
                                                 s.fpsPatched, s.fpsBoot, s.fpsGpa);
        case Stats::Fps::Ok: break;
    }
    return fmt("%.1f", s.fpsValue);
}

tsl::Color fpsColor(const Stats& s) {
    if (s.fps != Stats::Fps::Ok) return tsl::unfocusedColor;
    if (s.fpsValue >= 55.f) return tsl::Color(0x4, 0xE, 0x6, 0xF);
    if (s.fpsValue >= 28.f) return tsl::Color(0xF, 0xC, 0x3, 0xF);
    return tsl::Color(0xF, 0x4, 0x4, 0xF);
}

class MonitorGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame("NX2 Monitor", APP_VERSION);
        auto* drawer = new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            const Stats& s = g_stats;
            const tsl::Color head = tsl::headerTextColor;
            const tsl::Color text = tsl::defaultTextColor;
            const tsl::Color dim = tsl::unfocusedColor;
            const s32 lx = x + 20, vx = x + 190;
            s32 cy = y + 30;
            auto section = [&](const char* name) {
                cy += 10;
                r->drawString(name, false, lx, cy, 20, head);
                cy += 32;
            };
            auto row = [&](const char* label, const std::string& value, tsl::Color c) {
                r->drawString(label, false, lx, cy, 18, dim);
                r->drawString(value, false, vx, cy, 18, c);
                cy += 28;
            };
            const std::string na = "-";

            section("System");
            row("Modus", s.docked ? "TV" : "Handheld", text);
            row("Titel", s.titleId.empty() || s.titleId == ult::NULL_STR ? "kein Spiel" : s.titleId, text);

            section("Bildrate");
            row("FPS", fpsText(s), fpsColor(s));
            if (s.fps == Stats::Fps::Ok && s.fpsValue > 0.f)
                row("Frametime", fmt("%.1f ms (max %.1f)", s.frameMs, s.frameMaxMs), text);

            section("Takt");
            row("CPU", s.clocks && s.cpuMHz ? fmt("%u MHz", s.cpuMHz) : na, text);
            row("GPU", s.clocks && s.gpuMHz ? fmt("%u MHz", s.gpuMHz) : na, text);
            row("RAM", s.clocks && s.emcMHz ? fmt("%u MHz", s.emcMHz) : na, text);

            // The kernel reports a core's idle time only to a thread on that core, and ovll
            // may run on no core but the system's: then there is nothing to show.
            if (g_coreCount > 0) {
                section("CPU-Last");
                for (int i = 0; i < g_coreCount; ++i) {
                    const int p = g_cores[i].loadPermille.load(std::memory_order_relaxed);
                    char label[16];
                    std::snprintf(label, sizeof(label), "Kern %d", g_cores[i].core);
                    row(label, p < 0 ? na : fmt("%d.%d %%", p / 10, p % 10), p < 0 ? text : loadColor(p));
                }
            }

            section("Temperatur");
            row("SoC", s.soc ? fmt("%.1f °C", s.socC) : na, s.soc ? tempColor(s.socC) : text);
            row("Platine", s.pcb ? fmt("%.1f °C", s.pcbC) : na, s.pcb ? tempColor(s.pcbC) : text);
            row("Lüfter", s.fan ? fmt("%.0f %%", s.fanLevel * 100.f) : na, text);

            section("Akku");
            row("Akku", s.battery ? fmt("%u %%%s", s.batteryPct, s.charging ? " (lädt)" : "") : na, text);

            cy += 20;
            r->drawString("Y: Mini-Modus (bleibt im Spiel sichtbar)", false, lx, cy, 16, dim);
            (void)w;
            (void)h;
        });
        frame->setContent(drawer);
        return frame;
    }

    void update() override {
        const u64 now = armGetSystemTick();
        if (m_next == 0 || now >= m_next) {
            refresh();
            m_next = now + armGetSystemTickFreq() / 2;
        }
    }

    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override;

private:
    u64 m_next = 0;
};

// ---------------------------------------------------------------- Mini mode
//
// A small panel in the top left corner that stays on screen while the game is played:
// libtesla's Status Monitor mode (IS_STATUS_MONITOR_DIRECTIVE, lastMode "mini") keeps it
// shown on HOME, power and the open combo, and the input goes to the game. The open
// combo, which handleInput then gets, goes back to the full view.

void setMiniMode(bool on) {
    FullMode = !on;
    deactivateOriginalFooter = on;
    lastMode = on ? "mini" : "";
    tsl::hlp::requestForeground(!on);
}

bool isLaunchCombo(u64 keysDown, u64 keysHeld) {
    const u64 combo = tsl::cfg::launchCombo;
    if (combo == 0) return false;
    // (a C hold passes the whole combo in keysDown, with nothing held)
    return (keysDown & combo) == combo || ((keysHeld & combo) == combo && (keysDown & combo) != 0);
}

class MiniGui : public tsl::Gui {
public:
    MiniGui() { setMiniMode(true); }

    tsl::elm::Element* createUI() override {
        return new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32, s32, s32, s32) {
            // No frame draws a background here, so the full view's last frame would stay:
            // everything but the panel is transparent
            r->clearScreen();
            const Stats& s = g_stats;
            const tsl::Color text = tsl::defaultTextColor;
            const tsl::Color dim = tsl::unfocusedColor;
            std::string l0 = s.fps == Stats::Fps::Ok
                ? (s.fpsValue > 0.f ? fmt("FPS %.0f  %.1f ms", s.fpsValue, s.frameMs) : std::string("FPS 0"))
                : "FPS " + fpsText(s);
            std::string l1 = s.clocks ? fmt("CPU %u  GPU %u  RAM %u", s.cpuMHz, s.gpuMHz, s.emcMHz) : "Takt -";
            std::string l2 = s.soc ? fmt("SoC %.0f°C", s.socC) : "SoC -";
            if (s.pcb) l2 += fmt("  PCB %.0f°C", s.pcbC);
            if (s.fan) l2 += fmt("  Lüfter %.0f%%", s.fanLevel * 100.f);
            std::string l3 = s.battery ? fmt("Akku %u%%%s", s.batteryPct, s.charging ? "+" : "") : "Akku -";
            l3 += s.docked ? "  TV" : "  Handheld";

            const s32 x = 8, y = 8, pad = 8, lh = 22, fs = 16;
            s32 wmax = 0;
            for (const std::string* l : {&l0, &l1, &l2, &l3})
                wmax = std::max(wmax, r->getTextDimensions(*l, false, fs).first);
            r->drawRect(x, y, wmax + 2 * pad, 4 * lh + pad, tsl::Color(0x0, 0x0, 0x0, 0xB));
            s32 cy = y + pad + fs;
            r->drawString(l0, false, x + pad, cy, fs, fpsColor(s));
            cy += lh;
            r->drawString(l1, false, x + pad, cy, fs, text);
            cy += lh;
            r->drawString(l2, false, x + pad, cy, fs, s.soc ? tempColor(s.socC) : dim);
            cy += lh;
            r->drawString(l3, false, x + pad, cy, fs, text);
        });
    }

    void update() override {
        // A showing claims the input again (Tesla's show): give it back to the game
        if (ult::currentForeground.load(std::memory_order_acquire))
            tsl::hlp::requestForeground(false);
        const u64 now = armGetSystemTick();
        if (m_next == 0 || now >= m_next) {
            refresh();
            m_next = now + armGetSystemTickFreq() / 2;
        }
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (isLaunchCombo(keysDown, keysHeld)) {
            setMiniMode(false);
            tsl::goBack();
            return true;
        }
        return true;   // nothing reaches Tesla's own handling (B would close the overlay)
    }

private:
    u64 m_next = 0;
};

bool MonitorGui::handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) {
    if (keysDown & KEY_Y) {
        tsl::changeTo<MiniGui>();
        return true;
    }
    return false;
}

class MonitorOverlay : public tsl::Overlay {
public:
    void initServices() override {
        logLine("---- nx2-monitor " APP_VERSION " start");
        startCoreSamplers();
        logLine("cores: %d sampler(s)", g_coreCount);
        refresh();
        logLine("first refresh done");
    }
    void exitServices() override { closeServices(); }
    std::unique_ptr<tsl::Gui> loadInitialGui() override { return initially<MonitorGui>(); }
};

}  // namespace

int main(int argc, char** argv) {
    return tsl::loop<MonitorOverlay>(argc, argv);
}
