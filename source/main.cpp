// NX2 Monitor: a system monitor overlay for Switch 2 (kaiHEN + Ultrahand's nx-ovlloader).
//
// It shows what any process with system services can read, for whatever game runs:
// clocks (clkrst), CPU load per core (idle ticks), temperatures (ts), fan, battery (psm),
// RAM of the system pools, handheld/TV and the running title. Each value is read
// best-effort: a service the overlay cannot reach shows "-" and is not asked again.
// FPS and frame times are not here: they can only be measured inside the game.

#define TESLA_INIT_IMPL
#include <ultra.hpp>
#include <tesla.hpp>
#include <exception_wrap.hpp>

#include <atomic>
#include <cstdio>
#include <string>

namespace {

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
bool g_memOk = true;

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
    bool mem = false;
    u64 appUsed = 0, appTotal = 0, sysUsed = 0, sysTotal = 0;
};

Stats g_stats;

void readClocks(Stats& s) {
    if (!g_clkOk) return;
    if (!g_clkInit) {
        g_clkInit = true;
        g_clkOk = R_SUCCEEDED(clkrstInitialize());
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
        g_fanOk = R_SUCCEEDED(fanInitialize());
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

void readMemory(Stats& s) {
    if (!g_memOk) return;
    const bool ok =
        R_SUCCEEDED(svcGetSystemInfo(&s.appTotal, SystemInfoType_TotalPhysicalMemorySize, INVALID_HANDLE,
                                     PhysicalMemorySystemInfo_Application)) &&
        R_SUCCEEDED(svcGetSystemInfo(&s.appUsed, SystemInfoType_UsedPhysicalMemorySize, INVALID_HANDLE,
                                     PhysicalMemorySystemInfo_Application)) &&
        R_SUCCEEDED(svcGetSystemInfo(&s.sysTotal, SystemInfoType_TotalPhysicalMemorySize, INVALID_HANDLE,
                                     PhysicalMemorySystemInfo_System)) &&
        R_SUCCEEDED(svcGetSystemInfo(&s.sysUsed, SystemInfoType_UsedPhysicalMemorySize, INVALID_HANDLE,
                                     PhysicalMemorySystemInfo_System));
    s.mem = ok;
    if (!ok) g_memOk = false;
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
    readMemory(s);
    g_stats = std::move(s);
}

void closeServices() {
    stopCoreSamplers();
    if (g_fanInit && g_fanOk) {
        fanControllerClose(&g_fan);
        fanExit();
    }
    if (g_clkInit && g_clkOk) clkrstExit();
    g_fanInit = g_clkInit = false;
    g_fanOk = g_clkOk = g_memOk = true;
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
            s32 cy = y + 40;
            auto section = [&](const char* name) {
                cy += 14;
                r->drawString(name, false, lx, cy, 20, head);
                cy += 34;
            };
            auto row = [&](const char* label, const std::string& value, tsl::Color c) {
                r->drawString(label, false, lx, cy, 18, dim);
                r->drawString(value, false, vx, cy, 18, c);
                cy += 30;
            };
            const std::string na = "-";

            section("System");
            row("Modus", s.docked ? "TV" : "Handheld", text);
            row("Titel", s.titleId.empty() || s.titleId == ult::NULL_STR ? "kein Spiel" : s.titleId, text);

            section("Takt");
            row("CPU", s.clocks && s.cpuMHz ? fmt("%u MHz", s.cpuMHz) : na, text);
            row("GPU", s.clocks && s.gpuMHz ? fmt("%u MHz", s.gpuMHz) : na, text);
            row("RAM", s.clocks && s.emcMHz ? fmt("%u MHz", s.emcMHz) : na, text);

            section("CPU-Last");
            if (g_coreCount == 0) {
                row("Kerne", na, text);
            } else {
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

            section("Akku & Speicher");
            row("Akku", s.battery ? fmt("%u %%%s", s.batteryPct, s.charging ? " (lädt)" : "") : na, text);
            row("RAM Spiel", s.mem ? fmt("%lu / %lu MB", s.appUsed >> 20, s.appTotal >> 20) : na, text);
            row("RAM System", s.mem ? fmt("%lu / %lu MB", s.sysUsed >> 20, s.sysTotal >> 20) : na, text);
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
            m_next = now + armGetSystemTickFreq();
        }
    }

private:
    u64 m_next = 0;
};

class MonitorOverlay : public tsl::Overlay {
public:
    void initServices() override {
        startCoreSamplers();
        refresh();
    }
    void exitServices() override { closeServices(); }
    std::unique_ptr<tsl::Gui> loadInitialGui() override { return initially<MonitorGui>(); }
};

}  // namespace

int main(int argc, char** argv) {
    return tsl::loop<MonitorOverlay>(argc, argv);
}
