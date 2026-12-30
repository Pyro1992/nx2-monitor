// NX2 Monitor: a system monitor overlay for Switch 2 (kaiHEN + Ultrahand's nx-ovlloader).
//
// Full view, two pages (left / right):
//   1 "Monitor": the running game (name, version, title ID, build ID), clocks, temperatures,
//     fan and battery, with bars and the peaks since the game started.
//   2 "Details": play time, battery details and charger, network (Wi-Fi, IP, FTP), system.
// Mini mode (Y): a small panel that stays on screen in the game. X picks where: top, bottom,
// or a bar of one line across the top edge (the overlay restarts itself with a 1280x30 frame).
//
// Frame rate and render size: counted inside the game by Lite Salt (ppkantorski, kaiHEN 1.0.0), or
// before 1.0.0 the frame rate by kaiHEN's own attach module (subsdk_fps). Both keep a block "HKFPS001"
// in the game's memory; the overlay finds it through RO's ro:dmnt and reads it (from NX2 FPS 0.1.1).
//
// Every value is read best-effort: a service the overlay cannot reach shows "-" and is not
// asked again. Services stay open while the overlay runs; what belongs to a game (name,
// build ID, play statistics) is read once per game start.
//
// The overlay runs in nx-ovlloader's process, which kaiHEN starts under a policy that
// allows only syscalls 0x01-0x29, 0x34-0x35, 0x40-0x45 and 0x51-0x52: any other one
// (svcGetSystemInfo, 0x6F, for the RAM pools) ends the loader with every overlay.
// sdmc:/kaihen/nx2-monitor.log gets a line when a service is first opened, and nothing
// while it runs (SD writes during a game made it stutter).

#define TESLA_INIT_IMPL
#include <ultra.hpp>
#include <tesla.hpp>
#include <exception_wrap.hpp>
#include <kaihen.h>

#include "inflate.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string.h>
#include <sys/stat.h>
#include <vector>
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

std::string fmt(const char* f, auto... args) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), f, args...);
    return buf;
}

size_t cstrLen(const char* s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

u64 nowS() { return armGetSystemTick() / armGetSystemTickFreq(); }

// ---------------------------------------------------------------- settings

constexpr const char* kConfigDir = "sdmc:/config/nx2-monitor";
constexpr const char* kConfigPath = "sdmc:/config/nx2-monitor/config.ini";

enum MiniPos { kMiniTop = 0, kMiniBottom = 1, kMiniBar = 2 };
const char* const kMiniPosName[] = {"oben", "unten", "Leiste oben"};

// The values the mini panel and the bar can show (the page "Anzeige" picks them)
enum Item {
    kItTime, kItPlay, kItFps, kItFrameMs, kItCpu, kItCpuLoad, kItGpu, kItGpuLoad, kItRam, kItPower,
    kItSoc, kItPcb, kItSkin, kItCpuTemp, kItGpuTemp, kItMemTemp, kItFan, kItBat, kItBatTemp, kItLcd, kItMode, kItGameCpu, kItRes, kItCount
};
constexpr u32 bit(Item i) { return 1u << i; }
constexpr u32 kMiniDefault = bit(kItFps) | bit(kItFrameMs) | bit(kItCpu) | bit(kItGpu) | bit(kItRam) | bit(kItSoc) |
                             bit(kItPcb) | bit(kItFan) | bit(kItBat) | bit(kItBatTemp) | bit(kItMode) |
                             bit(kItGameCpu) | bit(kItRes);
constexpr u32 kBarDefault = bit(kItTime) | bit(kItFps) | bit(kItPlay) | bit(kItCpu) | bit(kItGpu) | bit(kItRam) |
                            bit(kItSoc) | bit(kItPcb) | bit(kItFan) | bit(kItBat) | bit(kItBatTemp);
constexpr int kPages = 4;   // Monitor, Details, Sky-OC, Anzeige

struct Settings {
    int miniPos = kMiniTop;    // where the mini panel goes (MiniPos)
    int page = 0;              // full view page
    u32 miniItems = kMiniDefault, barItems = kBarDefault;
    bool onlyGame = true;      // mini panel and bar: only while a game is in front (off on HOME / no game)
    bool skyOc = true;         // read Sky OC's values (sky-clk plugin through kaiHEN)
} g_cfg;

// Bar mode: started with this argument, the overlay's frame is one line across the screen
constexpr const char* kBarArg = "--nx2bar";
constexpr u16 kBarFbW = 1280, kBarFbH = 30;
bool g_barMode = false;

void loadSettings() {
    FILE* f = std::fopen(kConfigPath, "r");
    if (!f) return;
    char line[96];
    while (std::fgets(line, sizeof(line), f)) {
        int v = 0;
        unsigned u = 0;
        if (std::sscanf(line, "mini_pos=%d", &v) == 1) g_cfg.miniPos = (v >= 0 && v <= 2) ? v : 0;
        else if (std::sscanf(line, "mini_bottom=%d", &v) == 1) g_cfg.miniPos = v ? kMiniBottom : kMiniTop;   // (0.4.0)
        else if (std::sscanf(line, "page=%d", &v) == 1) g_cfg.page = (v >= 0 && v < kPages) ? v : 0;
        else if (std::sscanf(line, "mini_items=%x", &u) == 1) g_cfg.miniItems = u;
        else if (std::sscanf(line, "bar_items=%x", &u) == 1) g_cfg.barItems = u;
        else if (std::sscanf(line, "only_game=%d", &v) == 1) g_cfg.onlyGame = v != 0;
        else if (std::sscanf(line, "sky_oc=%d", &v) == 1) g_cfg.skyOc = v != 0;
    }
    std::fclose(f);
}

void saveSettings() {
    mkdir("sdmc:/config", 0777);
    mkdir(kConfigDir, 0777);
    FILE* f = std::fopen(kConfigPath, "w");
    if (!f) return;
    std::fprintf(f, "mini_pos=%d\npage=%d\nmini_items=%x\nbar_items=%x\nonly_game=%d\nsky_oc=%d\n", g_cfg.miniPos, g_cfg.page,
                 g_cfg.miniItems, g_cfg.barItems, g_cfg.onlyGame ? 1 : 0, g_cfg.skyOc ? 1 : 0);
    std::fclose(f);
}

// ---------------------------------------------------------------- services

// A service opened on first use and kept; a failure is remembered and not retried.
struct Lazy {
    bool tried = false, ok = false;
    template <typename F>
    bool open(const char* name, F init) {
        if (!tried) {
            tried = true;
            const Result rc = init();
            ok = R_SUCCEEDED(rc);
            logLine("%s: rc=0x%x", name, rc);
        }
        return ok;
    }
};

Lazy g_clk, g_fan, g_psm, g_nifm, g_ns, g_pdm;
FanController g_fanCtl{};
ClkrstSession g_clkSes[3]{};
bool g_clkSesOk[3]{};

void closeServices() {
    if (g_clk.ok) {
        for (int i = 0; i < 3; i++)
            if (g_clkSesOk[i]) clkrstCloseSession(&g_clkSes[i]);
        clkrstExit();
    }
    if (g_fan.ok) {
        fanControllerClose(&g_fanCtl);
        fanExit();
    }
    if (g_psm.ok) psmExit();
    if (g_nifm.ok) nifmExit();
    if (g_ns.ok) nsExit();
    if (g_pdm.ok) pdmqryExit();
    g_clk = g_fan = g_psm = g_nifm = g_ns = g_pdm = Lazy{};
    std::memset(g_clkSesOk, 0, sizeof(g_clkSesOk));
}

// ---------------------------------------------------------------- the running game

struct Game {
    u64 pid = 0, tid = 0;
    bool running = false;
    std::string titleId, buildId, name, version;
    u64 launchPosix = 0;        // from the play log; 0: unknown
    bool stats = false;
    u32 playMinutes = 0, launches = 0;
};
Game g_game;

/// "Titles" of a NACP in the system's language (German first), plain or compressed
std::string nacpName(const NacpStruct& nacp) {
    static NacpLanguageEntry entries[32];
    int count = 16;
    if (nacp.titles_data_format == 1) {
        const auto& c = nacp.lang_data.compressed_data;
        const size_t n = rawinflate::raw(c.buffer, std::min<size_t>(c.buffer_size, sizeof(c.buffer)), entries,
                                      sizeof(entries));
        if (n < sizeof(NacpLanguageEntry)) return {};
        count = static_cast<int>(n / sizeof(NacpLanguageEntry));
    } else {
        std::memcpy(entries, nacp.lang_data.lang, sizeof(nacp.lang_data.lang));
    }
    // NACP order: 0 AmericanEnglish, 1 BritishEnglish, 2 Japanese, 3 French, 4 German, ...
    static const int prefer[] = {4, 0, 1};
    for (int i : prefer)
        if (i < count && entries[i].name[0]) return std::string(entries[i].name, cstrLen(entries[i].name, sizeof(entries[i].name)));
    for (int i = 0; i < count; i++)
        if (entries[i].name[0]) return std::string(entries[i].name, cstrLen(entries[i].name, sizeof(entries[i].name)));
    return {};
}

void readControlData(Game& g) {
    if (!g_ns.open("ns", [] { return nsInitialize(); })) return;
    auto* d = static_cast<NsApplicationControlData*>(std::malloc(sizeof(NsApplicationControlData)));
    if (!d) {
        logLine("ns: no memory for the control data");
        return;
    }
    u64 size = 0;
    Result rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, g.tid, d, sizeof(*d), &size);
    if (R_FAILED(rc))
        rc = nsGetApplicationControlData(NsApplicationControlSource_CacheOnly, g.tid, d, sizeof(*d), &size);
    if (R_SUCCEEDED(rc) && size >= sizeof(NacpStruct)) {
        g.name = nacpName(d->nacp);
        g.version.assign(d->nacp.display_version, cstrLen(d->nacp.display_version, sizeof(d->nacp.display_version)));
        logLine("ns: %016lX format %u name '%s' version '%s'", g.tid, d->nacp.titles_data_format, g.name.c_str(),
                g.version.c_str());
    } else {
        logLine("ns: %016lX rc=0x%x size %lu", g.tid, rc, size);
    }
    std::free(d);
}

/// The newest launch of @p tid in the play log, as PosixTime
u64 findLaunch(u64 tid) {
    s32 total = 0, first = 0, last = 0;
    if (R_FAILED(pdmqryGetAvailablePlayEventRange(&total, &first, &last)) || total <= 0) return 0;
    static PdmPlayEvent ev[16];
    // the launch is followed by focus events (HOME, applets): look back up to 128 events
    for (s32 end = last; end >= first && last - end < 128; end -= 16) {
        const s32 start = std::max(first, end - 15);
        s32 out = 0;
        if (R_FAILED(pdmqryQueryPlayEvent(start, ev, 16, &out)) || out <= 0) return 0;
        for (s32 i = std::min<s32>(out, end - start + 1) - 1; i >= 0; i--) {
            const PdmPlayEvent& e = ev[i];
            if (e.play_event_type != PdmPlayEventType_Applet) continue;
            const u64 id = (static_cast<u64>(e.event_data.applet.program_id[0]) << 32) | e.event_data.applet.program_id[1];
            if (id != tid) continue;
            if (e.event_data.applet.event_type == PdmAppletEventType_Launch) return e.timestamp_user;
            if (e.event_data.applet.event_type == PdmAppletEventType_Exit) return 0;   // (an older run)
        }
        if (start == first) break;
    }
    return 0;
}

void readPlayLog(Game& g) {
    if (!g_pdm.open("pdm:qry", [] { return pdmqryInitialize(); })) return;
    g.launchPosix = findLaunch(g.tid);
    PdmPlayStatistics st{};
    if (R_SUCCEEDED(pdmqryQueryPlayStatisticsByApplicationId(g.tid, false, &st))) {
        g.stats = true;
        g.playMinutes = static_cast<u32>(st.playtime / 60000000000ULL);
        g.launches = st.total_launches;
    }
}

struct Peaks {
    u32 cpu = 0, gpu = 0, emc = 0;
    float soc = 0.f, pcb = 0.f, bat = 0.f, fan = 0.f;
} g_peak;

void updateGame() {
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) {
        if (g_game.running) g_game = Game{};
        return;
    }
    if (g_game.running && pid == g_game.pid) return;
    Game g;
    g.pid = pid;
    g.running = true;
    if (R_FAILED(pmdmntGetProgramId(&g.tid, pid))) g.tid = 0;
    g.titleId = fmt("%016lX", g.tid);
    const std::string bid = ult::getBuildIdAsString();
    if (bid != ult::NULL_STR) g.buildId = bid;
    if (g.tid) {
        readControlData(g);
        readPlayLog(g);
    }
    // No launch in the play log: the time this game process was first seen, kept on the SD card
    // so the bar's restart of the overlay keeps it (one small write per game start)
    if (g.tid && !g.launchPosix) {
        constexpr const char* kSeen = "sdmc:/config/nx2-monitor/game.ini";
        unsigned long long spid = 0, sposix = 0;
        if (FILE* f = std::fopen(kSeen, "r")) {
            if (std::fscanf(f, "pid=%llu posix=%llu", &spid, &sposix) != 2) spid = sposix = 0;
            std::fclose(f);
        }
        if (spid == pid && sposix) {
            g.launchPosix = sposix;
        } else {
            const time_t now = time(nullptr);
            g.launchPosix = now > 0 ? static_cast<u64>(now) : 0;
            mkdir("sdmc:/config", 0777);
            mkdir(kConfigDir, 0777);
            if (FILE* f = std::fopen(kSeen, "w")) {
                std::fprintf(f, "pid=%llu posix=%llu\n", static_cast<unsigned long long>(pid),
                             static_cast<unsigned long long>(g.launchPosix));
                std::fclose(f);
            }
        }
        logLine("game %s: launch not in the play log, first seen %llu", g.titleId.c_str(),
                static_cast<unsigned long long>(g.launchPosix));
    }
    g_game = std::move(g);
    g_peak = Peaks{};
}

// ---------------------------------------------------------------- frame rate
//
// Block layout (read from subsdk_fps, 16.12.2026; offsets from the magic):
//   0x00 u64 magic "HKFPS001"       0x08 u32 version (2)
//   0x0c u32 flags (bit 2: presents seen)
//   0x10 u32 sequence: odd while the module writes
//   0x1c u32 frames in the last window (>= 1 s) = frames per second
//   0x20 u64 frames presented          0x28 u64 tick of the last present
//   0x30 u32[10] last frame times in ticks, ring; 0x58 u32 next ring slot
//   (version 2 of kaiHEN main-sean-attach_fps e4975e1 adds after it: 0x5c windows,
//    0x60 u32[4] each window's fps, 0x70 reserved; the part read here is unchanged)
// 0x100 before it, at the start of the attach module's data, the core sampler's block
// "HKCPULD1" (KaihenCpuLoad version 1, kaiHEN attach/source/fps.h): the game's cores' load.
// The game's memory is read through RO, never with debug syscalls (not in the loader's policy).

constexpr char kFpsMagic[8] = {'H', 'K', 'F', 'P', 'S', '0', '0', '1'};
constexpr u32 kFpsPresenting = 1u << 2;
constexpr int kFpsRing = 10;

struct FpsBlock {
    char magic[8];
    u32 version;
    u32 flags;
    u32 seq;
    u32 unk14;
    u32 unk18;
    u32 fps;
    u64 frames;
    u64 lastTick;
    u32 frameTicks[kFpsRing];
    u32 ringNext;
};
static_assert(sizeof(FpsBlock) == 0x60);

constexpr char kCpuMagic[8] = {'H', 'K', 'C', 'P', 'U', 'L', 'D', '1'};
constexpr u64 kCpuBlockBefore = 0x100;   // the CPU block's distance before the FPS block
constexpr int kCpuCores = 8;

struct CpuBlock {
    char magic[8];
    u32 version;
    u32 coreMask;               // the game's cores (of 0-7)
    u32 seq;                    // odd while a core is written
    u32 status;                 // 0: sampling
    u64 idle[kCpuCores];        // idle ticks over the core's last window
    u64 window[kCpuCores];      // that window, in ticks
    u64 updated[kCpuCores];     // tick it was taken (0: never)
};
static_assert(sizeof(CpuBlock) == 0xd8);

/// The game's cores' load from kaiHEN's attach module
struct GameCpu {
    bool ok = false;
    int n = 0;                  // cores with a value
    u8 core[kCpuCores] = {};    // their numbers
    u8 pct[kCpuCores] = {};     // their load, %
    u8 max = 0;                 // the busiest one
} g_gcpu;

enum class FpsState { NoGame, NoAccess, NoModule, Waiting, Paused, Ok };

struct Fps {
    FpsState state = FpsState::NoGame;
    u32 fps = 0;
    float frameMs = 0.f;
} g_fps;

// Lite Salt (ppkantorski) puts a second block 0x80 behind the frame-rate block: the sizes the game
// draws at (source/core/res.h, version 4). kaiHEN's old counter has none there.
constexpr char kResMagic[8] = {'G', 'A', 'M', 'R', 'E', 'S', '0', '1'};
constexpr u64 kResBlockAfter = 0x80;

struct ResSize {
    u16 w, h;
    u32 calls;
};
struct ResBlock {
    char magic[8];
    u32 version;
    u32 status;
    u32 seq;                    // odd while being written
    u32 variables;
    ResSize render[8];          // depth targets
    ResSize viewport[8];
};
static_assert(sizeof(ResBlock) == 0x98);

/// The size the game draws at; 0 while unknown
struct GameRes {
    u32 w = 0, h = 0;
} g_res;

struct FpsReader {
    Service ro{};
    bool roOpen = false;
    u64 pid = 0;
    Handle proc = INVALID_HANDLE;
    u64 block = 0;
    u64 retryAt = 0;
    FpsState lastFail = FpsState::NoGame;
    u64 lastFrames = 0, lastFramesTick = 0;
    bool logged = false;
} g_fr;

void fpsDropProcess() {
    g_gcpu = GameCpu{};
    g_res = GameRes{};
    if (g_fr.proc != INVALID_HANDLE) svcCloseHandle(g_fr.proc);
    g_fr.proc = INVALID_HANDLE;
    g_fr.block = 0;
    g_fr.pid = 0;
    g_fr.lastFrames = g_fr.lastFramesTick = 0;
    g_fr.logged = false;
}

void fpsClose() {
    fpsDropProcess();
    if (g_fr.roOpen) serviceClose(&g_fr.ro);
    g_fr.roOpen = false;
}

// The block sits near the start of a read-write code region: the first bytes of Lite Salt's core
// (kaiHEN 1.0.0; the same layout), 0x100 into subsdk_fps (kaiHEN's attach
// module, HOME Menu games), 0x1140 into kaiHEN's hbloader (homebrew, counted by libounce's frame
// counter, main-frame-counter): the first 8 KB of every read-write code region are looked at (heap,
// alias and stack skipped).
u64 fpsFindBlock(Handle proc) {
    struct { u64 start, end; } skip[3] = {};
    const u32 kinds[3][2] = {{InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
                             {InfoType_AliasRegionAddress, InfoType_AliasRegionSize},
                             {InfoType_StackRegionAddress, InfoType_StackRegionSize}};
    for (int i = 0; i < 3; i++) {
        u64 a = 0, sz = 0;
        if (R_SUCCEEDED(svcGetInfo(&a, kinds[i][0], proc, 0)) && R_SUCCEEDED(svcGetInfo(&sz, kinds[i][1], proc, 0)))
            skip[i] = {a, a + sz};
    }
    // on the heap, page aligned: a buffer in the overlay's own .bss can be in memory kaiHEN's RO cannot map
    // for IPC (0.9.3/0.9.4: rc=0xd401, InvalidCurrentMemory, as soon as it grew to 8 KB)
    constexpr size_t kScan = 0x2000;
    static u8* buf = static_cast<u8*>(std::aligned_alloc(0x1000, kScan));
    if (!buf) return 0;
    u64 addr = 0;
    int regions = 0, mutableRegions = 0;
    for (int guard = 0; guard < 4096; guard++) {
        bool jumped = false;
        for (const auto& r : skip)
            if (r.end > r.start && addr >= r.start && addr < r.end) {
                addr = r.end;
                jumped = true;
            }
        if (jumped && addr == 0) break;
        MemoryInfo mi{};
        if (R_FAILED(kaihenQueryApplicationMemory(&g_fr.ro, proc, addr, &mi))) break;
        regions++;
        if (mi.type == MemType_CodeMutable && (mi.perm & Perm_R) && mi.size >= sizeof(FpsBlock)) {
            mutableRegions++;
            // read in 1 KB pieces, as 0.9.2 did (a larger read can be refused): a refused piece ends the region
            // A page RO cannot map (kaiHEN's hbloader: its first read-write page, rc=0xd401) is skipped and
            // left zero; the counter block is in the page after it (+0x1140).
            const size_t want = mi.size < kScan ? mi.size : kScan;
            std::memset(buf, 0, want);
            size_t n = 0;
            while (n < want) {
                const size_t piece = want - n < 0x400 ? want - n : 0x400;
                const Result rrc = kaihenReadApplicationMemory(&g_fr.ro, proc, mi.addr + n, buf + n, piece);
                if (R_FAILED(rrc)) {
                    if (!g_fr.logged) logLine("fps: read 0x%lx+0x%lx: rc=0x%x", mi.addr, n, rrc);
                    n = (n + 0x1000) & ~static_cast<size_t>(0xfff);
                    continue;
                }
                n += piece;
            }
            if (n > want) n = want;
            for (size_t off = 0; off + sizeof(FpsBlock) <= n; off += 8)
                if (std::memcmp(buf + off, kFpsMagic, sizeof(kFpsMagic)) == 0) {
                    logLine("fps: block at 0x%lx (+0x%lx), %d regions", mi.addr + off, off, regions);
                    return mi.addr + off;
                }
        }
        const u64 next = mi.addr + mi.size;
        if (next <= addr || next == 0) break;
        addr = next;
    }
    if (!g_fr.logged) {
        logLine("fps: no block: %d regions, %d read-write code", regions, mutableRegions);
        g_fr.logged = true;
    }
    return 0;
}

bool fpsReadBlock(FpsBlock& b) {
    for (int tries = 0; tries < 4; tries++) {
        if (R_FAILED(kaihenReadApplicationMemory(&g_fr.ro, g_fr.proc, g_fr.block, &b, sizeof(b)))) return false;
        if (std::memcmp(b.magic, kFpsMagic, sizeof(kFpsMagic)) != 0) return false;
        if (b.seq & 1) continue;   // the module is writing
        u32 seq2 = 0;
        if (R_FAILED(kaihenReadApplicationMemory(&g_fr.ro, g_fr.proc, g_fr.block + offsetof(FpsBlock, seq), &seq2,
                                                 sizeof(seq2))))
            return false;
        if (seq2 == b.seq) return true;
    }
    return true;   // a busy game: take the last read
}

// The core sampler visits the game's cores in turn, 100 ms each: a value older than 2 s is stale.
void readGameCpu(u64 now, u64 freq) {
    GameCpu c{};
    CpuBlock b{};
    if (g_fr.block >= kCpuBlockBefore &&
        R_SUCCEEDED(kaihenReadApplicationMemory(&g_fr.ro, g_fr.proc, g_fr.block - kCpuBlockBefore, &b, sizeof(b))) &&
        std::memcmp(b.magic, kCpuMagic, sizeof(kCpuMagic)) == 0 && b.version == 1 && b.status == 0) {
        for (int i = 0; i < kCpuCores; i++) {
            if (!(b.coreMask & (1u << i)) || !b.updated[i] || !b.window[i] || b.idle[i] > b.window[i]) continue;
            if (now > b.updated[i] && now - b.updated[i] > 2 * freq) continue;
            const u32 pct = static_cast<u32>(100 - b.idle[i] * 100 / b.window[i]);
            c.core[c.n] = static_cast<u8>(i);
            c.pct[c.n] = static_cast<u8>(pct);
            c.max = std::max<u8>(c.max, c.pct[c.n]);
            c.n++;
        }
        c.ok = c.n > 0;
    }
    g_gcpu = c;
}

/// The most used size with a screen's shape: shadow maps and the like are square or odd
bool pickSize(const ResSize (&sizes)[8], GameRes& out) {
    u32 best = 0;
    for (const ResSize& z : sizes) {
        if (!z.calls || z.h < 270 || z.w * 10u < z.h * 15u || z.w * 10u > z.h * 24u || z.calls <= best) continue;
        best = z.calls;
        out = {z.w, z.h};
    }
    return best != 0;
}

void readGameRes() {
    ResBlock b{};
    if (R_FAILED(kaihenReadApplicationMemory(&g_fr.ro, g_fr.proc, g_fr.block + kResBlockAfter, &b, sizeof(b))) ||
        std::memcmp(b.magic, kResMagic, sizeof(kResMagic)) != 0 || b.version != 4) {
        g_res = GameRes{};
        return;
    }
    if (b.seq & 1) return;   // the module is writing: the last value stays
    GameRes res{};
    if (!pickSize(b.render, res)) pickSize(b.viewport, res);
    g_res = res;
}

void readFps() {
    Fps& s = g_fps;
    const u64 now = armGetSystemTick();
    const u64 freq = armGetSystemTickFreq();
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) {
        if (g_fr.pid) fpsDropProcess();
        s.state = FpsState::NoGame;
        return;
    }
    if (pid != g_fr.pid) {
        fpsDropProcess();
        g_fr.pid = pid;
        g_fr.retryAt = 0;
    }
    if (g_fr.block == 0) {
        // the search walks the game's memory map: at most every 3 s
        if (now < g_fr.retryAt) {
            s.state = g_fr.lastFail;
            return;
        }
        g_fr.retryAt = now + 3 * freq;
        if (!g_fr.roOpen) {
            const Result rc = kaihenOpenProcessMemoryService(&g_fr.ro);
            if (R_FAILED(rc)) {
                if (!g_fr.logged) logLine("fps: ro:dmnt open: rc=0x%x", rc);
                g_fr.logged = true;
                s.state = g_fr.lastFail = FpsState::NoAccess;
                return;
            }
            g_fr.roOpen = true;
        }
        Result prc = 0;
        if (g_fr.proc == INVALID_HANDLE && R_FAILED(prc = kaihenGetApplicationProcess(&g_fr.ro, pid, &g_fr.proc))) {
            g_fr.proc = INVALID_HANDLE;
            if (!g_fr.logged) logLine("fps: process %lu: rc=0x%x", pid, prc);
            g_fr.logged = true;
            s.state = g_fr.lastFail = FpsState::NoAccess;
            return;
        }
        g_fr.block = fpsFindBlock(g_fr.proc);
        if (g_fr.block == 0) {
            s.state = g_fr.lastFail = FpsState::NoModule;
            return;
        }
    }
    FpsBlock b{};
    if (!fpsReadBlock(b)) {
        fpsDropProcess();
        g_fr.pid = pid;
        s.state = FpsState::NoModule;
        return;
    }
    readGameCpu(now, freq);
    readGameRes();
    if (!(b.flags & kFpsPresenting) || b.frames == 0) {
        s.state = FpsState::Waiting;
        return;
    }
    if (b.frames != g_fr.lastFrames) {
        g_fr.lastFrames = b.frames;
        g_fr.lastFramesTick = now;
    }
    // no new frame for a second: paused, loading or on HOME
    if (g_fr.lastFramesTick && now - g_fr.lastFramesTick > freq) {
        // (a suspended game is not held: the handle is let go and the block found again)
        fpsDropProcess();
        g_fr.pid = pid;
        g_fr.retryAt = now + 3 * freq;
        s.state = g_fr.lastFail = FpsState::Paused;
        return;
    }
    s.state = FpsState::Ok;
    s.fps = b.fps;
    u64 sum = 0;
    int n = 0;
    for (int i = 0; i < kFpsRing; i++)
        if (b.frameTicks[i]) {
            sum += b.frameTicks[i];
            n++;
        }
    s.frameMs = n ? static_cast<float>(sum) / n * 1000.f / static_cast<float>(freq) : 0.f;
}

/// What the frame-rate row says when there is no number
const char* fpsWhy(FpsState st) {
    switch (st) {
        case FpsState::Paused: return "Pause";
        case FpsState::Waiting: return "wartet auf Bild";
        case FpsState::NoModule: return "kein FPS-Zähler (Lite Salt?)";
        case FpsState::NoAccess: return "kein Zugriff";
        default: return "-";
    }
}

// ---------------------------------------------------------------- Sky OC (sky-clk plugin)
//
// Sky OC's kaiHEN plugin "sky-clk" serves its clock context through kaiHEN's plugin service
// (Source/sky-clk/common/include/skyclk/kaihen_proto.h): GetCurrentContext (2) runs through a
// staging slot, ReadBegin (0x100) then ReadChunk (0x101) 64 bytes at a time. Only the context's
// "stable" part is used, whose layout sky-clk promises never to change.

struct SkyStable {
    u32 freqs[5];        // Hz: CPU, GPU, MEM, governor, display
    u32 realFreqs[5];
    u32 overrideFreqs[5];
    s32 temps[11];       // m°C: SoC, PCB, skin, battery, PMIC, CPU, GPU, MEM, PLLX, AO, BQ24193
    s32 power[2];        // mW: now, average
    u32 partLoad[10];    // EMC, EMC CPU, GPU (‰), CPU max (‰), battery, fan, RAM bandwidth ...
    u32 voltages[7];     // µV: SoC, VDD2, CPU, GPU, VDDQ, display; battery in mV
};
static_assert(sizeof(SkyStable) == 180);

struct Sky {
    bool ok = false;
    SkyStable v{};
} g_sky;
bool g_skyOk = false;   // g_skySrv is open
Service g_skySrv{};

// The HEN session is opened once and kept while the overlay shows. RO, which hands it out, waits
// for HEN meanwhile, and HEN waits for RO while it prepares a game's start: a new session every
// second (up to 0.9.6) could meet such a start, and both waited forever (black screen, HOME
// frozen, 2026-12-24). Asked over the kept session, HEN alone answers.
Service g_hen{};
bool g_henOk = false;
u64 g_henRetryAt = 0;

void henClose() {
    if (g_henOk) serviceClose(&g_hen);
    g_henOk = false;
}

// Called when the overlay starts, too: with "Nur im Spiel" the first read would come just as a
// game starts.
Result henOpen() {
    if (g_henOk) return 0;
    const u64 now = armGetSystemTick();
    if (now < g_henRetryAt) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    g_henRetryAt = now + 10 * armGetSystemTickFreq();
    Service ro{};
    Result rc = kaihenGetRoSession(&ro);   // borrowed, not closed
    if (R_FAILED(rc)) return rc;
    rc = kaihenOpenHomebrewSession(&ro, &g_hen);
    if (R_FAILED(rc)) return rc;
    g_henOk = true;
    logLine("sky-clk: HEN session opened");
    return 0;
}

Result skyOpen() {
    const Result hrc = henOpen();
    if (R_FAILED(hrc)) return hrc;
    HenPluginName name{};
    std::strncpy(name.name, "sky-clk", sizeof(name.name) - 1);
    const Result rc = henOpenPlugin(&g_hen, &name, &g_skySrv);
    // a kernel result: the session itself is gone (HEN was reloaded). Another one says the
    // plugin does not run: the session stays.
    if (R_FAILED(rc) && R_MODULE(rc) == Module_Kernel) henClose();
    return rc;
}

void skyClose();
bool skyRead();

/// Reads Sky OC's values when something on the screen needs them. The plugin session is opened
/// for the one read and closed right after: a session kept open while the overlay was hidden
/// came with a freeze on starting hbmenu.
void readSky(bool want) {
    g_sky.ok = false;
    if (!want || !g_cfg.skyOc) {
        if (!g_cfg.skyOc) henClose();
        return;
    }
    g_sky.ok = skyRead();
    skyClose();
}

bool skyRead() {
    static Result lastRc = 1;
    const Result rc = skyOpen();
    if (rc != lastRc) logLine("sky-clk: rc=0x%x", rc);   // once, and when it changes
    lastRc = rc;
    g_skyOk = R_SUCCEEDED(rc);
    if (!g_skyOk) return false;
    struct { u32 cmd, inSize; u8 in[56]; } begin{};
    struct { u32 slot, total; } reply{};
    begin.cmd = 2;   // GetCurrentContext
    if (R_FAILED(serviceDispatchInOut(&g_skySrv, 0x100, begin, reply))) return false;
    static u8 ctx[0x500];
    if (reply.total < sizeof(SkyStable) || reply.total > sizeof(ctx)) return false;
    // read it all, so the plugin releases the slot
    for (u32 off = 0; off < reply.total;) {
        const u32 len = std::min<u32>(reply.total - off, 64);
        struct { u32 slot, offset, len; } chunk{reply.slot, off, len};
        struct { u8 bytes[64]; } msg{};
        if (R_FAILED(serviceDispatchInOut(&g_skySrv, 0x101, chunk, msg))) return false;
        std::memcpy(ctx + off, msg.bytes, len);
        off += len;
    }
    std::memcpy(&g_sky.v, ctx, sizeof(SkyStable));
    return true;
}

void skyClose() {
    if (g_skyOk) serviceClose(&g_skySrv);
    g_skyOk = false;
}

constexpr u32 kSkyItems = (1u << kItCpuLoad) | (1u << kItGpuLoad) | (1u << kItPower) | (1u << kItSkin) |
                          (1u << kItCpuTemp) | (1u << kItGpuTemp) | (1u << kItMemTemp) | (1u << kItLcd);

// ---------------------------------------------------------------- the other values

struct Stats {
    bool docked = false;
    bool clocks = false;
    u32 cpuMHz = 0, gpuMHz = 0, emcMHz = 0;
    bool soc = false, pcb = false;
    float socC = 0.f, pcbC = 0.f;
    bool fan = false;
    float fanPct = 0.f;
    bool battery = false;
    u32 batteryPct = 0;
    bool charging = false;
    bool batInfo = false;
    float batC = 0.f, batV = 0.f, batHealth = 0.f;
    PsmChargerType charger = PsmChargerType_Unconnected;       // from the charge info fields
    PsmChargerType chargerType = PsmChargerType_Unconnected;   // from GetChargerType
    float chgV = 0.f, chgA = 0.f;
    // network
    bool net = false;
    int wifiBars = -1;             // 0-3, -1: no Wi-Fi
    bool ethernet = false;
    std::string ssid, ip;
    u64 posix = 0;                 // the user clock, for the play time
};
Stats g_stats;

struct Static {
    bool read = false;
    std::string firmware, kaihen;
    int ftpPort = -1;
    std::string ftpName;
} g_static;

/// The value of "key=" in an ini file, or -1
int iniInt(const char* path, const char* key) {
    FILE* f = std::fopen(path, "r");
    if (!f) return -1;
    char line[160];
    int v = -1;
    const size_t kl = std::strlen(key);
    while (std::fgets(line, sizeof(line), f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (std::strncmp(p, key, kl) == 0) {
            p += kl;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '=' || *p == ':') {
                p++;
                while (*p == ' ' || *p == '=') p++;
                v = std::atoi(p);
                break;
            }
        }
    }
    std::fclose(f);
    return v;
}

bool exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

void readStatic() {
    if (g_static.read) return;
    g_static.read = true;
    SetSysFirmwareVersion fw{};
    if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
        g_static.firmware.assign(fw.display_version, cstrLen(fw.display_version, sizeof(fw.display_version)));
    // kaiHEN's release version: the first "version" in kaihen/system.json
    if (FILE* f = std::fopen("sdmc:/kaihen/system.json", "r")) {
        char buf[512];
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        std::fclose(f);
        if (const char* p = std::strstr(buf, "\"version\"")) {
            p = std::strchr(p + 9, '"');
            const char* e = p ? std::strchr(p + 1, '"') : nullptr;
            if (p && e) g_static.kaihen.assign(p + 1, e);
        }
    }
    // FTP: ftpsrv (its own config), sys-ftpd, or sphaira's built-in server (port 5000 unless set)
    int port = iniInt("sdmc:/config/ftpsrv/config.ini", "port");
    if (port > 0) {
        g_static.ftpPort = port;
        g_static.ftpName = "ftpsrv";
    } else if ((port = iniInt("sdmc:/config/sys-ftpd/config.ini", "port")) > 0) {
        g_static.ftpPort = port;
        g_static.ftpName = "sys-ftpd";
    } else if (iniInt("sdmc:/config/sphaira/config.ini", "ftp_enabled") == 1) {
        port = iniInt("sdmc:/config/sphaira/config.ini", "port");
        g_static.ftpPort = port > 0 ? port : 5000;
        g_static.ftpName = "sphaira";
    }
    logLine("static: firmware '%s' kaihen '%s' ftp %s:%d", g_static.firmware.c_str(), g_static.kaihen.c_str(),
            g_static.ftpName.c_str(), g_static.ftpPort);
}

void readClocks(Stats& s) {
    static const PcvModuleId ids[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
    if (!g_clk.tried) {
        if (g_clk.open("clkrst", [] { return clkrstInitialize(); }))
            for (int i = 0; i < 3; i++) g_clkSesOk[i] = R_SUCCEEDED(clkrstOpenSession(&g_clkSes[i], ids[i], 3));
    }
    if (!g_clk.ok) return;
    u32* out[3] = {&s.cpuMHz, &s.gpuMHz, &s.emcMHz};
    for (int i = 0; i < 3; i++) {
        u32 hz = 0;
        if (g_clkSesOk[i] && R_SUCCEEDED(clkrstGetClockRate(&g_clkSes[i], &hz))) {
            *out[i] = hz / 1000000u;
            s.clocks = true;
        }
    }
}

void readFan(Stats& s) {
    if (!g_fan.open("fan", [] {
            Result rc = fanInitialize();
            if (R_SUCCEEDED(rc)) {
                rc = fanOpenController(&g_fanCtl, 0x3D000001);
                if (R_FAILED(rc)) fanExit();
            }
            return rc;
        }))
        return;
    float lvl = 0.f;
    if (R_SUCCEEDED(fanControllerGetRotationSpeedLevel(&g_fanCtl, &lvl))) {
        s.fanPct = lvl * 100.f;
        s.fan = true;
    }
}

void readBattery(Stats& s) {
    s.battery = ult::powerGetDetails(&s.batteryPct, &s.charging);
    if (s.batteryPct > 100) s.batteryPct = 100;
    if (!g_psm.open("psm", [] { return psmInitialize(); })) return;
    // The charger: GetChargerType is what Ultrahand's "charging" is based on. The type in the
    // charge info fields said "Unconnected" on Switch 2 while a charger was in.
    PsmChargerType ct = PsmChargerType_Unconnected;
    if (R_SUCCEEDED(psmGetChargerType(&ct))) s.chargerType = ct;
    PsmBatteryChargeInfoFields f{};
    if (R_FAILED(psmGetBatteryChargeInfoFields(&f))) return;
    // plausible values only: the layout could differ on a newer system
    const float c = f.temperature_celcius / 1000.f, v = f.battery_charge_milli_voltage / 1000.f,
                age = f.battery_age_percentage / 1000.f;
    if (c < -20.f || c > 100.f || v < 2.5f || v > 5.5f || age <= 0.f || age > 120.f) return;
    s.batInfo = true;
    s.batC = c;
    s.batV = v;
    s.batHealth = age;
    s.charger = f.charger_type;
    s.chgV = f.charger_input_voltage_limit / 1000.f;
    s.chgA = f.charger_input_current_limit / 1000.f;
    // logged when the charger changes, to see what Switch 2 gives
    static int lastLogged = -1;
    const int key = static_cast<int>(s.chargerType) * 16 + static_cast<int>(f.charger_type);
    if (key != lastLogged) {
        lastLogged = key;
        logLine("charger: type %d, fields type %d, in %u mV / %u mA, power role %u",
                static_cast<int>(s.chargerType), static_cast<int>(f.charger_type), f.charger_input_voltage_limit,
                f.charger_input_current_limit, static_cast<unsigned>(f.usb_power_role));
    }
}

void readNetwork(Stats& s) {
    if (!g_nifm.open("nifm", [] { return nifmInitialize(NifmServiceType_User); })) return;
    NifmInternetConnectionType type{};
    u32 strength = 0;
    NifmInternetConnectionStatus status{};
    if (R_SUCCEEDED(nifmGetInternetConnectionStatus(&type, &strength, &status))) {
        s.net = true;
        if (type == NifmInternetConnectionType_WiFi) s.wifiBars = static_cast<int>(std::min<u32>(strength, 3));
        s.ethernet = type == NifmInternetConnectionType_Ethernet;
    }
    u32 ip = 0;
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip)
        s.ip = fmt("%u.%u.%u.%u", ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff, ip >> 24);
    if (s.wifiBars >= 0) {
        static NifmNetworkProfileData profile;
        if (R_SUCCEEDED(nifmGetCurrentNetworkProfile(&profile))) {
            const auto& w = profile.wireless_setting_data;
            s.ssid.assign(w.ssid, std::min<size_t>(w.ssid_len, sizeof(w.ssid) - 1));
        }
    }
}

/// Everything, or (mini) only what the mini panel shows
void refresh(bool mini) {
    static u64 lastSlow = 0;
    Stats s = g_stats;
    s.clocks = s.soc = s.pcb = s.fan = false;
    readClocks(s);
    s.soc = R_SUCCEEDED(ult::ReadSocTemperature(&s.socC, false));
    s.pcb = R_SUCCEEDED(ult::ReadPcbTemperature(&s.pcbC, false));
    readFan(s);
    readFps();
    // full view: the pages Sky-OC and Anzeige; mini panel and bar: a chosen Sky OC value
    const u32 chosen = g_barMode ? g_cfg.barItems : g_cfg.miniItems;
    readSky(mini ? (chosen & kSkyItems) != 0 : g_cfg.page >= 2);
    // the rest changes slowly: every 2 s
    const u64 t = nowS();
    if (lastSlow == 0 || t - lastSlow >= 2) {
        lastSlow = t;
        s.docked = ult::consoleIsDocked();
        s.batInfo = false;
        readBattery(s);
        updateGame();
        if (!mini) {
            readStatic();
            s.net = false;
            s.wifiBars = -1;
            s.ethernet = false;
            s.ssid.clear();
            s.ip.clear();
            readNetwork(s);
        }
        TimeCalendarTime ct{};
        (void)ct;
        // (Tesla closes the time service after start-up: newlib's clock, the user system clock as
        // the play log's timestamps, works without it)
        const time_t now = time(nullptr);
        if (now > 0) s.posix = static_cast<u64>(now);
    }
    // peaks since the game started
    if (s.clocks) {
        g_peak.cpu = std::max(g_peak.cpu, s.cpuMHz);
        g_peak.gpu = std::max(g_peak.gpu, s.gpuMHz);
        g_peak.emc = std::max(g_peak.emc, s.emcMHz);
    }
    if (s.soc) g_peak.soc = std::max(g_peak.soc, s.socC);
    if (s.pcb) g_peak.pcb = std::max(g_peak.pcb, s.pcbC);
    if (s.batInfo) g_peak.bat = std::max(g_peak.bat, s.batC);
    if (s.fan) g_peak.fan = std::max(g_peak.fan, s.fanPct);
    g_stats = std::move(s);
}

// ---------------------------------------------------------------- drawing

using tsl::Color;
// 4-bit RGBA
const Color cWhite(0xF, 0xF, 0xF, 0xF);
const Color cDim(0xA, 0xA, 0xB, 0xF);
const Color cFaint(0x6, 0x6, 0x7, 0xF);
const Color cGreen(0x4, 0xE, 0x6, 0xF);
const Color cYellow(0xF, 0xC, 0x3, 0xF);
const Color cOrange(0xF, 0x8, 0x2, 0xF);
const Color cRed(0xF, 0x4, 0x4, 0xF);
const Color cCyan(0x4, 0xD, 0xF, 0xF);
const Color cBlue(0x5, 0x9, 0xF, 0xF);
const Color cPurple(0xB, 0x7, 0xF, 0xF);
const Color cTrack(0x3, 0x3, 0x4, 0xC);

Color tempColor(float c) {
    if (c >= 80.f) return cRed;
    if (c >= 70.f) return cOrange;
    if (c >= 60.f) return cYellow;
    return cGreen;
}
Color batteryColor(u32 pct) {
    if (pct <= 15) return cRed;
    if (pct <= 30) return cYellow;
    return cGreen;
}
// Against the game's own target (30 or 60): holding it is green, a drop yellow, a big drop red
Color fpsColor(u32 fps) {
    const float target = fps > 40 ? 60.f : 30.f;
    if (fps >= target * 0.93f) return cGreen;
    if (fps >= target * 0.8f) return cYellow;
    return cRed;
}
// A core near 100 % limits the game (the busiest core counts)
Color cpuLoadColor(u32 pct) {
    if (pct >= 95) return cRed;
    if (pct >= 80) return cOrange;
    if (pct >= 60) return cYellow;
    return cGreen;
}
Color fanColor(float pct) {
    if (pct >= 80.f) return cOrange;
    if (pct >= 50.f) return cYellow;
    return cCyan;
}

std::string hm(u64 seconds) {
    const u64 h = seconds / 3600, m = (seconds / 60) % 60;
    return h ? fmt("%lu h %02lu min", h, m) : fmt("%lu min", m);
}

std::string truncate(tsl::gfx::Renderer* r, const std::string& s, s32 maxW, u32 size) {
    if (r->getTextDimensions(s, false, size).first <= maxW) return s;
    std::string t = s;
    while (!t.empty() && r->getTextDimensions(t + "…", false, size).first > maxW) {
        // drop one UTF-8 character
        size_t n = t.size() - 1;
        while (n > 0 && (static_cast<unsigned char>(t[n]) & 0xC0) == 0x80) n--;
        t.resize(n);
    }
    return t + "…";
}

// A row: label, value, an optional bar (fraction 0-1, colour, peak marker)
struct Painter {
    tsl::gfx::Renderer* r;
    s32 x, w, cy;
    s32 lx() const { return x + 20; }
    s32 vx() const { return x + 128; }
    s32 bx() const { return x + 262; }
    s32 bw() const { return w - (262 + 24); }

    void section(const char* name, Color accent, const std::string& right = {}) {
        cy += 8;
        r->drawRect(lx(), cy - 15, 4, 18, accent);
        r->drawString(name, false, lx() + 12, cy, 19, cWhite);
        if (!right.empty()) {
            const s32 tw = r->getTextDimensions(right, false, 15).first;
            r->drawString(right, false, x + w - 22 - tw, cy, 15, cDim);
        }
        cy += 27;
    }
    void row(const char* label, const std::string& value, Color c, float bar = -1.f, Color barColor = cGreen,
             float peak = -1.f) {
        r->drawString(label, false, lx(), cy, 16, cDim);
        r->drawString(value, false, vx(), cy, 16, c);
        if (bar >= 0.f) drawBar(bar, barColor, peak);
        cy += 24;
    }
    void drawBar(float f, Color c, float peak) {
        f = std::clamp(f, 0.f, 1.f);
        const s32 by = cy - 10, bh = 8, bwid = bw();
        r->drawRoundedRect(bx(), by, bwid, bh, 4, cTrack);
        const s32 fw = static_cast<s32>(bwid * f);
        if (fw >= 4) r->drawRoundedRect(bx(), by, fw, bh, 4, c);
        if (peak >= 0.f) {
            const s32 px = bx() + static_cast<s32>(bwid * std::clamp(peak, 0.f, 1.f));
            r->drawRect(std::min(px, bx() + bwid - 2), by - 3, 2, bh + 6, cWhite);
        }
    }
    void text(const std::string& s, Color c, u32 size = 16, s32 indent = 0) {
        r->drawString(s, false, lx() + indent, cy, size, c);
        cy += size + 8;
    }
};

// nominal maxima for the bars: Switch 2 stock clocks reach about these (overclocks pass them)
constexpr float kCpuMax = 2000.f, kGpuMax = 1400.f, kEmcMax = 3200.f;
float tempFrac(float c) { return (c - 25.f) / (95.f - 25.f); }

void drawPageMonitor(Painter& p) {
    const Stats& s = g_stats;
    const Game& g = g_game;
    const std::string na = "-";

    p.section("Spiel", cCyan, g.running && !g.version.empty() ? "v" + g.version : std::string());
    if (g.running) {
        const std::string name = g.name.empty() ? "unbekannt" : g.name;
        p.r->drawString(truncate(p.r, name, p.w - 44, 20), false, p.lx(), p.cy, 20, cWhite);
        p.cy += 28;
        const Fps& f = g_fps;
        if (f.state == FpsState::Ok)
            p.row("FPS", f.frameMs > 0.f ? fmt("%u   %.1f ms", f.fps, f.frameMs) : fmt("%u", f.fps), fpsColor(f.fps),
                  f.fps / 60.f, fpsColor(f.fps));
        else
            p.row("FPS", fpsWhy(f.state), cDim);
        if (g_res.w) p.row("Auflösung", fmt("%u x %u", g_res.w, g_res.h), cWhite);
        if (g_gcpu.ok) {
            std::string v;
            // up to 6 cores: compact, and no bar (the values would run into it)
            for (int i = 0; i < g_gcpu.n; i++) v += fmt(i ? " - %u" : "%u", g_gcpu.pct[i]);
            p.row("Kerne", v + " %", cpuLoadColor(g_gcpu.max));
        }
        p.row("Title-ID", g.titleId, cCyan);
        p.row("Build-ID", g.buildId.empty() ? na : g.buildId, cCyan);
    } else {
        p.text("Kein Spiel geöffnet", cDim);
    }

    p.section("Leistung", cPurple, s.docked ? "TV-Modus" : "Handheld");
    p.row("CPU", s.clocks && s.cpuMHz ? fmt("%u MHz", s.cpuMHz) : na, cWhite, s.cpuMHz / kCpuMax, cPurple,
          g_peak.cpu / kCpuMax);
    p.row("GPU", s.clocks && s.gpuMHz ? fmt("%u MHz", s.gpuMHz) : na, cWhite, s.gpuMHz / kGpuMax, cBlue,
          g_peak.gpu / kGpuMax);
    p.row("RAM", s.clocks && s.emcMHz ? fmt("%u MHz", s.emcMHz) : na, cWhite, s.emcMHz / kEmcMax, cCyan,
          g_peak.emc / kEmcMax);

    p.section("Temperatur", cOrange,
              g_peak.soc > 0.f ? fmt("max SoC %.0f°C", g_peak.soc) : std::string());
    p.row("SoC", s.soc ? fmt("%.1f °C", s.socC) : na, s.soc ? tempColor(s.socC) : cDim,
          s.soc ? tempFrac(s.socC) : -1.f, tempColor(s.socC), tempFrac(g_peak.soc));
    p.row("Platine", s.pcb ? fmt("%.1f °C", s.pcbC) : na, s.pcb ? tempColor(s.pcbC) : cDim,
          s.pcb ? tempFrac(s.pcbC) : -1.f, tempColor(s.pcbC), tempFrac(g_peak.pcb));
    if (s.batInfo)
        p.row("Akku", fmt("%.1f °C", s.batC), tempColor(s.batC + 15.f), tempFrac(s.batC), tempColor(s.batC + 15.f),
              tempFrac(g_peak.bat));
    p.row("Lüfter", s.fan ? fmt("%.0f %%", s.fanPct) : na, s.fan ? fanColor(s.fanPct) : cDim,
          s.fan ? s.fanPct / 100.f : -1.f, fanColor(s.fanPct), g_peak.fan / 100.f);

    p.section("Akku", cGreen, s.charging ? "lädt" : std::string());
    p.row("Ladung", s.battery ? fmt("%u %%", s.batteryPct) : na, s.battery ? batteryColor(s.batteryPct) : cDim,
          s.battery ? s.batteryPct / 100.f : -1.f, batteryColor(s.batteryPct));
}

const char* chargerName(PsmChargerType t) {
    switch (t) {
        case PsmChargerType_EnoughPower: return "Netzteil";
        case PsmChargerType_LowPower: return "schwaches Netzteil";
        case PsmChargerType_NotSupported: return "nicht unterstützt";
        default: return nullptr;
    }
}

void drawPageDetails(Painter& p) {
    const Stats& s = g_stats;
    const Game& g = g_game;
    const std::string na = "-";

    p.section("Spielzeit", cCyan);
    if (g.running) {
        p.row("Läuft seit", g.launchPosix && s.posix > g.launchPosix ? hm(s.posix - g.launchPosix) : na, cWhite);
        p.row("Gesamt", g.stats ? fmt("%u h %02u min", g.playMinutes / 60, g.playMinutes % 60) : na, cWhite);
        p.row("Starts", g.stats ? fmt("%u", g.launches) : na, cWhite);
    } else {
        p.text("Kein Spiel geöffnet", cDim);
    }

    p.section("Akku", cGreen);
    if (s.batInfo) {
        p.row("Spannung", fmt("%.2f V", s.batV), cWhite);
        p.row("Zustand", fmt("%.1f %%", s.batHealth), s.batHealth >= 80.f ? cGreen : s.batHealth >= 60.f ? cYellow : cRed);
        // the fields' type, else GetChargerType's (the fields said "Unconnected" with a charger in)
        const char* ch = chargerName(s.charger);
        if (!ch) ch = chargerName(s.chargerType);
        if (!ch && s.charging) ch = "angeschlossen";
        if (ch && s.chgV > 0.f && s.chgA > 0.f)
            p.row("Laden", fmt("%s %.0f V / %.1f A (%.0f W)", ch, s.chgV, s.chgA, s.chgV * s.chgA), cWhite);
        else
            p.row("Laden", ch ? ch : "nicht angeschlossen", ch ? cWhite : cDim);
    } else {
        p.row("Details", na, cDim);
    }

    p.section("Netzwerk", cBlue);
    if (s.wifiBars >= 0) {
        static const char* const bars[4] = {"schwach", "mittel", "gut", "sehr gut"};
        const Color bc = s.wifiBars >= 2 ? cGreen : s.wifiBars == 1 ? cYellow : cRed;
        p.row("WLAN", truncate(p.r, s.ssid.empty() ? "verbunden" : s.ssid, p.w - 160 - 90, 16), cWhite,
              (s.wifiBars + 1) / 4.f, bc);
        p.r->drawString(bars[s.wifiBars], false, p.bx(), p.cy - 24 - 12, 12, bc);
    } else {
        p.row("Verbindung", s.ethernet ? "LAN" : (s.net ? "keine" : na), s.ethernet ? cWhite : cDim);
    }
    p.row("IP", s.ip.empty() ? na : s.ip, s.ip.empty() ? cDim : cCyan);
    if (g_static.ftpPort > 0)
        p.row("FTP", s.ip.empty() ? fmt("Port %d (%s)", g_static.ftpPort, g_static.ftpName.c_str())
                                  : fmt("%s:%d", s.ip.c_str(), g_static.ftpPort),
              s.ip.empty() ? cDim : cCyan);

    p.section("System", cPurple);
    p.row("Firmware", g_static.firmware.empty() ? na : g_static.firmware, cWhite);
    p.row("kaiHEN", g_static.kaihen.empty() ? na : g_static.kaihen, cWhite);
    p.row("Overlay", APP_VERSION, cWhite);
    if (g_static.ftpPort > 0 && g_static.ftpName == "sphaira")
        p.text("FTP läuft nur, solange sphaira offen ist", cFaint, 13);
}

void drawPageSky(Painter& p);
extern bool g_shotReq;
bool isShotKey(u64 keysDown, u64 keysHeld);
void takeShot(tsl::gfx::Renderer* r);
void drawPageSelect(Painter& p);
int g_selRow = 0, g_selCol = 0;   // the page "Anzeige": item and column (0 Mini, 1 Leiste)

class MonitorGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame("NX2 Monitor", APP_VERSION);
        auto* drawer = new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            Painter p{r, x, w, y + 26};
            switch (g_cfg.page) {
                case 0: drawPageMonitor(p); break;
                case 1: drawPageDetails(p); break;
                case 2: drawPageSky(p); break;
                default: drawPageSelect(p); break;
            }

            // page dots and the keys, at the bottom of the content
            const s32 by = y + h - 14;
            const s32 cx = x + w / 2;
            for (int i = 0; i < kPages; i++)
                r->drawCircle(cx - (kPages - 1) * 8 + i * 16, by - 26, 4, true, i == g_cfg.page ? cWhite : cFaint);
            static const char* const kPageName[kPages] = {"Monitor", "Details", "Sky-OC", "Anzeige"};
            const std::string hint =
                g_cfg.page == 3 ? std::string("A: an/aus   Links/Rechts: Spalte   Y: Mini")
                : g_cfg.page == 2 ? std::string("Links/Rechts: Seite   A: Auslesen ") + (g_cfg.skyOc ? "aus" : "an") + "   Y: Mini"
                                : std::string("Links/Rechts: ") +
                                      (g_cfg.page > 0 ? kPageName[g_cfg.page - 1] : "") +
                                      (g_cfg.page > 0 && g_cfg.page < kPages - 1 ? " / " : "") +
                                      (g_cfg.page < kPages - 1 ? kPageName[g_cfg.page + 1] : "") +
                                      "   Y: Mini   X: " + kMiniPosName[g_cfg.miniPos];
            const s32 tw = r->getTextDimensions(hint, false, 14).first;
            r->drawString(hint, false, cx - tw / 2, by, 14, cFaint);
            if (g_shotReq) takeShot(r);
        });
        frame->setContent(drawer);
        return frame;
    }

    void update() override {
        const u64 now = armGetSystemTick();
        if (m_next == 0 || now >= m_next) {
            refresh(false);
            m_next = now + armGetSystemTickFreq() / 2;
        }
    }

    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override;

private:
    u64 m_next = 0;
};

// ---------------------------------------------------------------- selectable values

struct ItemDef {
    const char* name;   // on the page "Anzeige"
    int line;           // the mini panel's line
    bool sky;           // needs Sky OC's sky-clk plugin
};
const ItemDef kItems[kItCount] = {
    {"Uhrzeit", 0, false},       {"Spielzeit", 0, false},       {"FPS", 1, false},
    {"Bildzeit (ms)", 1, false}, {"CPU-Takt", 2, false},        {"CPU-Last", 2, true},
    {"GPU-Takt", 2, false},      {"GPU-Last", 2, true},         {"RAM-Takt", 2, false},
    {"Verbrauch", 3, true},      {"SoC-Temp.", 4, false},       {"Platine-Temp.", 4, false},
    {"Skin-Temp.", 4, true},     {"CPU-Temp.", 4, true},        {"GPU-Temp.", 4, true},
    {"RAM-Temp.", 4, true},      {"Lüfter", 4, false},          {"Akku", 5, false},
    {"Akku-Temp.", 5, false},    {"LCD Hz", 5, true},           {"TV/Handheld", 5, false},
    {"Spiel-CPU (Kerne)", 2, false}, {"Auflösung", 1, false},
};
constexpr int kMiniLines = 6;

struct Seg {
    std::string text;
    Color color;
};

Color tempColorMilli(s32 m) { return tempColor(m / 1000.f); }

/// The label and value of one item; false when it has nothing to show
bool itemSegs(int it, std::vector<Seg>& out) {
    const Stats& s = g_stats;
    const Sky& k = g_sky;
    const SkyStable& v = k.v;
    auto add = [&](const char* label, std::string value, Color c) {
        out.push_back({label, cDim});
        out.push_back({std::move(value), c});
        return true;
    };
    switch (it) {
        case kItTime: {
            char buf[16] = {};
            struct tm tmNow;
            if (ult::formatTime(buf, sizeof(buf), "%H:%M", ult::localTime(time(nullptr), &tmNow)) <= 0) return false;
            out.push_back({buf, cWhite});
            return true;
        }
        case kItPlay: {
            const Game& g = g_game;
            if (!g.running || !g.launchPosix || s.posix <= g.launchPosix) return false;
            const u64 sec = s.posix - g.launchPosix;
            return add("Spielzeit ", fmt("%lu:%02lu", sec / 3600, (sec / 60) % 60), cWhite);
        }
        case kItFps:
            if (g_fps.state == FpsState::Ok) return add("FPS ", fmt("%u", g_fps.fps), fpsColor(g_fps.fps));
            if (g_fps.state == FpsState::Paused) return add("FPS ", "Pause", cDim);
            return false;
        case kItFrameMs:
            if (g_fps.state != FpsState::Ok || g_fps.frameMs <= 0.f) return false;
            out.push_back({fmt("%.1f ms", g_fps.frameMs), cDim});
            return true;
        case kItCpu: return s.clocks && add("CPU ", fmt("%u", s.cpuMHz), cPurple);
        case kItGpu: return s.clocks && add("GPU ", fmt("%u", s.gpuMHz), cBlue);
        case kItRam: return s.clocks && add("RAM ", fmt("%u", s.emcMHz), cCyan);
        case kItCpuLoad: return k.ok && add("CPU ", fmt("%u%%", v.partLoad[3] / 10), cPurple);
        case kItGpuLoad: return k.ok && add("GPU ", fmt("%u%%", v.partLoad[2] / 10), cBlue);
        case kItPower:
            return k.ok && add("Verbr. ", fmt("%.1f W", std::abs(v.power[1]) / 1000.f), v.power[1] < 0 ? cWhite : cGreen);
        case kItSoc: return s.soc && add("SoC ", fmt("%.0f°", s.socC), tempColor(s.socC));
        case kItPcb: return s.pcb && add("PCB ", fmt("%.0f°", s.pcbC), tempColor(s.pcbC));
        case kItSkin: return k.ok && add("Skin ", fmt("%.0f°", v.temps[2] / 1000.f), tempColorMilli(v.temps[2]));
        case kItCpuTemp: return k.ok && add("CPU ", fmt("%.0f°", v.temps[5] / 1000.f), tempColorMilli(v.temps[5]));
        case kItGpuTemp: return k.ok && add("GPU ", fmt("%.0f°", v.temps[6] / 1000.f), tempColorMilli(v.temps[6]));
        case kItMemTemp: return k.ok && add("RAM ", fmt("%.0f°", v.temps[7] / 1000.f), tempColorMilli(v.temps[7]));
        case kItFan: return s.fan && add("Lüfter ", fmt("%.0f%%", s.fanPct), fanColor(s.fanPct));
        case kItBat:
            return s.battery &&
                   add("Akku ", fmt("%u%%%s", s.batteryPct, s.charging ? "+" : ""), batteryColor(s.batteryPct));
        case kItBatTemp:
            if (!s.batInfo) return false;
            out.push_back({fmt("%.0f°", s.batC), tempColor(s.batC + 15.f)});
            return true;
        case kItLcd: return k.ok && v.realFreqs[4] && add("LCD ", fmt("%u Hz", v.realFreqs[4]), cWhite);
        case kItRes: return g_res.w && add("", fmt("%up", g_res.h), cWhite);
        case kItMode: out.push_back({s.docked ? "TV" : "Handheld", cDim}); return true;
        case kItGameCpu: {
            if (!g_gcpu.ok) return false;
            std::string v;
            for (int i = 0; i < g_gcpu.n; i++) v += fmt(i ? "-%u" : "%u", g_gcpu.pct[i]);
            return add("Kerne ", v + "%", cpuLoadColor(g_gcpu.max));
        }
    }
    return false;
}

// ---------------------------------------------------------------- pages "Sky-OC" and "Anzeige"

void drawPageSky(Painter& p) {
    const Sky& k = g_sky;
    const SkyStable& v = k.v;
    if (!g_cfg.skyOc) {
        p.section("Sky OC", cCyan);
        p.text("Auslesen ist ausgeschaltet", cDim);
        p.text("A: einschalten", cWhite);
        return;
    }
    if (!k.ok) {
        p.section("Sky OC", cCyan);
        p.text("Sky OC (Plugin sky-clk) nicht gefunden", cDim);
        p.text("sdmc:/kaihen/plugins/sky-clk", cFaint, 13);
        return;
    }
    auto mhz = [](u32 hz) { return fmt("%u.%u MHz", hz / 1000000u, (hz / 100000u) % 10u); };
    // three label/value pairs side by side, for the temperatures
    auto tri = [&](const char* const lab[3], const s32 m[3]) {
        const s32 colW = (p.w - 40) / 3;
        for (int i = 0; i < 3; i++) {
            const s32 cx = p.lx() + i * colW;
            p.r->drawString(lab[i], false, cx, p.cy, 15, cDim);
            p.r->drawString(fmt("%.1f°", m[i] / 1000.f), false, cx + 58, p.cy, 15, tempColorMilli(m[i]));
        }
        p.cy += 24;
    };

    p.section("Takt", cPurple);
    p.row("CPU", mhz(v.realFreqs[0]) + fmt("   %.0f mV", v.voltages[2] / 1000.f), cWhite);
    p.row("GPU", mhz(v.realFreqs[1]) + fmt("   %.0f mV", v.voltages[3] / 1000.f), cWhite);
    p.row("RAM", mhz(v.realFreqs[2]) + fmt("   %u/%u mV", v.voltages[1] / 1000u, v.voltages[4] / 1000u), cWhite);

    p.section("Last", cBlue);
    p.row("CPU", fmt("%u %%", v.partLoad[3] / 10), cWhite, v.partLoad[3] / 1000.f, cPurple);
    p.row("GPU", fmt("%u %%", v.partLoad[2] / 10), cWhite, v.partLoad[2] / 1000.f, cBlue);

    p.section("Temperatur", cOrange);
    static const char* const kTop[3] = {"SoC", "Platine", "Skin"};
    static const char* const kBot[3] = {"CPU", "GPU", "RAM"};
    const s32 top[3] = {v.temps[0], v.temps[1], v.temps[2]}, bot[3] = {v.temps[5], v.temps[6], v.temps[7]};
    tri(kTop, top);
    tri(kBot, bot);

    // (the sign of the power says little: on a weak charger the battery can still lose charge)
    p.section("Strom", cGreen, g_stats.charging ? "Netzteil an" : "Akku");
    p.row("Jetzt", fmt("%.2f W", std::abs(v.power[0]) / 1000.f), cWhite);
    p.row("Schnitt", fmt("%.2f W", std::abs(v.power[1]) / 1000.f), cWhite);
    p.row("Akku", fmt("%u %%   %u mV   %.1f°", v.partLoad[4] / 1000u, v.voltages[6], v.temps[3] / 1000.f), cWhite);
    p.row("SoC / LCD", fmt("%u mV   ", v.voltages[0] / 1000u) +
                           (v.realFreqs[4] ? fmt("%u Hz", v.realFreqs[4]) : std::string("-")), cWhite);
}

void drawPageSelect(Painter& p) {
    p.section("Anzeige", cCyan, "Mini     Leiste");
    const s32 colMini = p.x + p.w - 128, colBar = p.x + p.w - 56;
    const s32 rh = 17;   // 23 values and two switches above the page dots
    for (int it = 0; it < kItCount; it++) {
        const bool sel = it == g_selRow;
        if (sel) p.r->drawRoundedRect(p.lx() - 6, p.cy - 15, p.w - 32, rh, 5, Color(0x3, 0x5, 0x8, 0xC));
        std::string name = kItems[it].name;
        if (kItems[it].sky) name += "  (Sky OC)";
        p.r->drawString(name, false, p.lx(), p.cy, 15, kItems[it].sky && !g_sky.ok ? cFaint : cWhite);
        for (int col = 0; col < 2; col++) {
            const bool on = (col == 0 ? g_cfg.miniItems : g_cfg.barItems) & (1u << it);
            const s32 bx = col == 0 ? colMini : colBar;
            if (sel && col == g_selCol) p.r->drawRoundedRect(bx - 4, p.cy - 15, 26, rh, 5, cBlue);
            p.r->drawRoundedRect(bx, p.cy - 11, 18, 12, 6, on ? cGreen : cTrack);
            p.r->drawCircle(on ? bx + 12 : bx + 6, p.cy - 5, 5, true, cWhite);
        }
        p.cy += rh;
    }
    // the last rows: one switch for both
    p.cy += 4;
    const std::pair<const char*, bool> both[2] = {{"Nur im Spiel (aus bei HOME / ohne Spiel)", g_cfg.onlyGame},
                                                  {"Sky-OC-Werte auslesen", g_cfg.skyOc}};
    for (int i = 0; i < 2; i++) {
        const bool sel = g_selRow == kItCount + i, on = both[i].second;
        if (sel) p.r->drawRoundedRect(p.lx() - 6, p.cy - 15, p.w - 32, rh, 5, Color(0x3, 0x5, 0x8, 0xC));
        p.r->drawString(both[i].first, false, p.lx(), p.cy, 15, cWhite);
        const s32 bx = colBar;
        if (sel) p.r->drawRoundedRect(bx - 4, p.cy - 15, 26, rh, 5, cBlue);
        p.r->drawRoundedRect(bx, p.cy - 11, 18, 12, 6, on ? cGreen : cTrack);
        p.r->drawCircle(on ? bx + 12 : bx + 6, p.cy - 5, 5, true, cWhite);
        p.cy += rh;
    }
}

// ---------------------------------------------------------------- debug screenshot
//
// The system's screenshot does not show the overlay on Switch 2 (Ultrahand takes it off the
// screen for the capture, since the capture fails with it on). So R3 saves the overlay's own
// picture: the frame just drawn, RGBA4444 block linear, as a 32-bit BMP with alpha in
// sdmc:/config/nx2-monitor/shots/. The background (frosted glass) is not in it.

bool g_shotReq = false;

/// R3 alone (the Ultrahand combo has R3 in it too)
bool isShotKey(u64 keysDown, u64 keysHeld) {
    return (keysDown & KEY_RSTICK) && !(keysHeld & (KEY_L | KEY_R | KEY_ZL | KEY_ZR | KEY_DDOWN | KEY_DUP));
}

void takeShot(tsl::gfx::Renderer* r) {
    g_shotReq = false;
    const u16* fb = static_cast<const u16*>(r->getCurrentFramebuffer());
    // the framebuffer's real size: with HiDPI 1.5x the logical one (672x1080 for 448x720)
    const u32 W = tsl::gfx::Renderer::physWidth(), H = tsl::gfx::Renderer::physHeight();
    if (!fb || !W || !H) {
        logLine("shot: no framebuffer");
        return;
    }
    mkdir(kConfigDir, 0777);
    mkdir("sdmc:/config/nx2-monitor/shots", 0777);
    char path[96];
    struct tm tmNow;
    const time_t now = time(nullptr);
    char stamp[32] = "0";
    if (ult::formatTime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", ult::localTime(now, &tmNow)) <= 0)
        std::snprintf(stamp, sizeof(stamp), "%lu", static_cast<unsigned long>(armGetSystemTick()));
    std::snprintf(path, sizeof(path), "sdmc:/config/nx2-monitor/shots/%s-%ux%u.bmp", stamp, W, H);
    FILE* f = std::fopen(path, "wb");
    if (!f) {
        logLine("shot: cannot write %s", path);
        return;
    }
    // BITMAPFILEHEADER + BITMAPV4HEADER (124 bytes in V5 style is not needed: V4 is 108)
    const u32 hdr = 14 + 108, img = W * H * 4;
    u8 h[14 + 108] = {};
    auto put16 = [&](u32 o, u16 v) { std::memcpy(h + o, &v, 2); };
    auto put32 = [&](u32 o, u32 v) { std::memcpy(h + o, &v, 4); };
    h[0] = 'B'; h[1] = 'M';
    put32(2, hdr + img);
    put32(10, hdr);
    put32(14, 108);
    put32(18, W);
    put32(22, static_cast<u32>(-static_cast<s32>(H)));   // top-down
    put16(26, 1);
    put16(28, 32);
    put32(30, 3);                                        // BI_BITFIELDS
    put32(34, img);
    put32(54, 0x00FF0000); put32(58, 0x0000FF00); put32(62, 0x000000FF); put32(66, 0xFF000000);
    put32(70, 0x57696E20);                               // 'Win ' (sRGB)
    std::fwrite(h, 1, hdr, f);
    static u8 row[1920 * 4];
    for (u32 y = 0; y < H; y++) {
        for (u32 x = 0; x < W && x < 1920; x++) {
            const u32 off = ((((y & 127) >> 4) + ((x >> 5) << 3) + ((y >> 7) * offsetWidthVar)) << 9) +
                            ((y & 8) << 5) + ((x & 16) << 3) + ((y & 6) << 4) + ((x & 8) << 1) + ((y & 1) << 3) +
                            (x & 7);
            const u16 c = fb[off];
            u8* o = row + x * 4;
            o[2] = static_cast<u8>((c & 0xF) * 17);          // r
            o[1] = static_cast<u8>(((c >> 4) & 0xF) * 17);   // g
            o[0] = static_cast<u8>(((c >> 8) & 0xF) * 17);   // b
            o[3] = static_cast<u8>(((c >> 12) & 0xF) * 17);  // a
        }
        std::fwrite(row, 1, W * 4, f);
    }
    std::fclose(f);
    logLine("shot: %s", path);
}

// ---------------------------------------------------------------- game in front
//
// The mini panel and the bar can stay off while no game is in front (setting only_game):
// with no game running, and with the game on HOME. What is in front is known to the vi2
// backend in this process (HOME presses, launches, the play-event log); it writes every
// change to /config/ultrahand/cache/ounce_front.bin at once, which is read here every 250 ms.
// While off, nothing is read and the game's process is not held (minimizing ACNH with the
// bar on froze the console, 2026-12-17).

/// 1 a game in front, 0 a game on HOME, -1 no game
int gameFront() {
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) return -1;
    struct { u64 magic, pid; s64 sec; s32 front, pad; } ff{};
    FILE* f = std::fopen("sdmc:/config/ultrahand/cache/ounce_front.bin", "rb");
    if (!f) return 1;
    const bool ok = std::fread(&ff, sizeof(ff), 1, f) == 1;
    std::fclose(f);
    if (!ok || ff.magic != 0x544E4F5246534F55ull || ff.pid != pid) return 1;
    return ff.front == 0 ? 0 : 1;
}

/// The Album, or hbmenu (Sphaira) and what it starts in the Album's place. While an overlay is on
/// screen, the vi2 backend chooses the picture behind it and knows only the game and the Home Menu:
/// a program that draws for itself in the Album stays a grey picture until the overlay goes.
bool albumRunning() {
    constexpr u64 kAlbum = 0x040000000000100DULL;
    u64 pid = 0;
    return R_SUCCEEDED(pmdmntGetProcessId(&pid, kAlbum)) && pid != 0;
}

/// Takes the mini panel / bar off the screen altogether (an empty frame is not enough: the
/// backend's choice of the picture behind it stays), or puts it back. Tesla still counts it as open.
bool g_offScreen = false;
void setOffScreen(bool off) {
    if (off == g_offScreen) return;
    g_offScreen = off;
    logLine(off ? "panel off the screen: the Album is open" : "panel back on the screen");
    uhBackendSetVisible(!off);
}

/// Whether the mini panel / bar shows now; checked every 250 ms. Going off lets go of the game.
bool g_panelOff = false;
bool panelOffNow() {
    static u64 s_next = 0;
    const u64 now = armGetSystemTick();
    if (now < s_next) return g_panelOff;
    s_next = now + armGetSystemTickFreq() / 4;
    const bool album = albumRunning();
    const bool off = album || (g_cfg.onlyGame && gameFront() != 1);
    setOffScreen(album);
    if (off && !g_panelOff) {
        logLine("panel off: %s, game process released", album ? "Album open" : "no game in front");
        fpsDropProcess();
        skyClose();
    }
    g_panelOff = off;
    return off;
}

// ---------------------------------------------------------------- Mini mode
//
// A small panel at the top (or bottom) of the overlay's side that stays on screen while
// the game is played: libtesla's Status Monitor mode (IS_STATUS_MONITOR_DIRECTIVE,
// lastMode "mini") keeps it shown on HOME, power and the open combo, and the input goes
// to the game. The open combo, which handleInput then gets, goes back to the full view.
// It reads once a second, and only what it shows.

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
            if (g_panelOff) return;
            std::vector<std::vector<Seg>> lines;
            for (int ln = 0; ln < kMiniLines; ln++) {
                std::vector<Seg> l;
                for (int it = 0; it < kItCount; it++) {
                    if (kItems[it].line != ln || !(g_cfg.miniItems & (1u << it))) continue;
                    std::vector<Seg> one;
                    if (!itemSegs(it, one)) continue;
                    if (!l.empty()) l.push_back({"  ", cDim});
                    l.insert(l.end(), one.begin(), one.end());
                }
                if (!l.empty()) lines.push_back(std::move(l));
            }
            if (lines.empty()) lines.push_back({{"NX2 Monitor: nichts gewählt", cDim}});

            const s32 pad = 8, lh = 21, fs = 15;
            s32 wmax = 0;
            for (const auto& l : lines) {
                s32 lw = 0;
                for (const Seg& sg : l) lw += r->getTextDimensions(sg.text, false, fs).first;
                wmax = std::max(wmax, lw);
            }
            const s32 ph = static_cast<s32>(lines.size()) * lh + pad;
            const s32 x = 8;
            const s32 y = g_cfg.miniPos == kMiniBottom ? static_cast<s32>(tsl::cfg::FramebufferHeight) - ph - 8 : 8;
            r->drawRoundedRect(x, y, wmax + 2 * pad, ph, 8, Color(0x0, 0x0, 0x0, 0xB));
            s32 cy = y + pad + fs - 1;
            for (const auto& l : lines) {
                s32 cx = x + pad;
                for (const Seg& sg : l) {
                    r->drawString(sg.text, false, cx, cy, fs, sg.color);
                    cx += r->getTextDimensions(sg.text, false, fs).first;
                }
                cy += lh;
            }
            if (g_shotReq) takeShot(r);
        });
    }

    void update() override {
        // A showing claims the input again (Tesla's show): give it back to the game
        if (ult::currentForeground.load(std::memory_order_acquire))
            tsl::hlp::requestForeground(false);
        if (panelOffNow()) {
            m_next = 0;   // read at once when it shows again
            return;
        }
        const u64 now = armGetSystemTick();
        if (m_next == 0 || now >= m_next) {
            refresh(true);
            m_next = now + armGetSystemTickFreq();
        }
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (isShotKey(keysDown, keysHeld)) g_shotReq = true;
        if (isLaunchCombo(keysDown, keysHeld)) {
            setOffScreen(false);
            setMiniMode(false);
            tsl::goBack();
            return true;
        }
        return true;   // nothing reaches Tesla's own handling (B would close the overlay)
    }

private:
    u64 m_next = 0;
};

// ---------------------------------------------------------------- Bar mode
//
// One line across the top edge of the screen (like Status Monitor's micro mode). Tesla's
// frame size is fixed when the overlay starts, so the overlay restarts itself for it: with
// kBarArg the frame is kBarFbW x kBarFbH and the bar is its first page; the open combo
// restarts it without, to the full view. --skipCombo shows it at once after the restart.

std::string selfPath() {
    return ult::OVERLAY_PATH + "nx2-monitor.ovl";
}

void relaunch(bool bar) {
    saveSettings();
    tsl::setNextOverlay(selfPath(), bar ? std::string(kBarArg) + " --skipCombo" : "--skipCombo");
    tsl::Overlay::get()->close();
}

class BarGui : public tsl::Gui {
public:
    BarGui() { setMiniMode(true); }

    tsl::elm::Element* createUI() override {
        return new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32, s32, s32, s32) {
            r->clearScreen();
            if (g_panelOff) {
                if (g_shotReq) g_shotReq = false;
                return;
            }
            std::vector<Seg> l;
            for (int it = 0; it < kItCount; it++) {
                if (!(g_cfg.barItems & (1u << it))) continue;
                std::vector<Seg> one;
                if (!itemSegs(it, one)) continue;
                if (!l.empty()) l.push_back({it == kItFrameMs || it == kItBatTemp ? "  " : "   |   ", cFaint});
                l.insert(l.end(), one.begin(), one.end());
            }

            const s32 W = static_cast<s32>(tsl::cfg::FramebufferWidth),
                      H = static_cast<s32>(tsl::cfg::FramebufferHeight);
            // a long selection gets a smaller font, so it still fits the 1280 px line
            s32 fs = 16, tw = 0;
            for (;; fs--) {
                tw = 0;
                for (const Seg& sg : l) tw += r->getTextDimensions(sg.text, false, fs).first;
                if (tw <= W - 16 || fs <= 11) break;
            }
            r->drawRect(0, 0, W, H, Color(0x0, 0x0, 0x0, 0xB));
            s32 cx = std::max<s32>(8, (W - tw) / 2);
            const s32 cy = (H + fs) / 2 - 2;
            for (const Seg& sg : l) {
                r->drawString(sg.text, false, cx, cy, fs, sg.color);
                cx += r->getTextDimensions(sg.text, false, fs).first;
            }
            if (g_shotReq) takeShot(r);
        });
    }

    void update() override {
        if (ult::currentForeground.load(std::memory_order_acquire))
            tsl::hlp::requestForeground(false);
        if (panelOffNow()) {
            m_next = 0;   // read at once when it shows again
            return;
        }
        const u64 now = armGetSystemTick();
        if (m_next == 0 || now >= m_next) {
            refresh(true);
            m_next = now + armGetSystemTickFreq();
        }
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (isShotKey(keysDown, keysHeld)) g_shotReq = true;
        if (isLaunchCombo(keysDown, keysHeld) && !m_leaving) {
            m_leaving = true;
            setOffScreen(false);
            setMiniMode(false);
            relaunch(false);
        }
        return true;
    }

private:
    u64 m_next = 0;
    bool m_leaving = false;
};

void toggleSky() {
    g_cfg.skyOc = !g_cfg.skyOc;
    g_sky.ok = false;
    saveSettings();
    refresh(false);
}

bool MonitorGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) {
    if (isShotKey(keysDown, keysHeld)) {
        g_shotReq = true;
        return true;
    }
    if (keysDown & KEY_Y) {
        if (g_cfg.miniPos == kMiniBar) relaunch(true);
        else tsl::changeTo<MiniGui>();
        return true;
    }
    if (keysDown & KEY_X) {
        g_cfg.miniPos = (g_cfg.miniPos + 1) % 3;
        saveSettings();
        return true;
    }
    if (g_cfg.page == 2 && keysDown & KEY_A) {   // the page "Sky-OC"
        toggleSky();
        return true;
    }
    if (g_cfg.page == 3) {   // the page "Anzeige"
        if (keysDown & KEY_DUP) {
            g_selRow = (g_selRow + kItCount + 1) % (kItCount + 2);
            return true;
        }
        if (keysDown & KEY_DDOWN) {
            g_selRow = (g_selRow + 1) % (kItCount + 2);
            return true;
        }
        if (keysDown & KEY_DRIGHT) {
            g_selCol = 1;
            return true;
        }
        if (keysDown & KEY_DLEFT) {
            if (g_selCol == 1) g_selCol = 0;
            else {
                g_cfg.page = 2;
                saveSettings();
            }
            return true;
        }
        if (keysDown & KEY_A && g_selRow == kItCount) {
            g_cfg.onlyGame = !g_cfg.onlyGame;
            saveSettings();
            return true;
        }
        if (keysDown & KEY_A && g_selRow == kItCount + 1) {
            toggleSky();
            return true;
        }
        if (keysDown & KEY_A) {
            u32& set = g_selCol == 0 ? g_cfg.miniItems : g_cfg.barItems;
            set ^= 1u << g_selRow;
            saveSettings();
            return true;
        }
        return keysDown & (KEY_DUP | KEY_DDOWN);
    }
    if (keysDown & KEY_DRIGHT && g_cfg.page < kPages - 1) {
        g_cfg.page++;
        if (g_cfg.page == 3) g_selCol = 0;
        saveSettings();
        return true;
    }
    if (keysDown & KEY_DLEFT && g_cfg.page > 0) {
        g_cfg.page--;
        saveSettings();
        return true;
    }
    return false;
}

class MonitorOverlay : public tsl::Overlay {
public:
    void initServices() override {
        logLine("---- nx2-monitor " APP_VERSION " start");
        loadSettings();
        if (g_cfg.skyOc) henOpen();
        refresh(false);
        logLine("first refresh done");
    }
    // Hidden, the overlay reads nothing: it must hold nothing either. A handle kept to a game
    // that then closes keeps its process from going away, and starting a game froze the console.
    void onHide() override {
        logLine("hidden: game process released");
        fpsDropProcess();
        skyClose();
        henClose();
    }
    void exitServices() override {
        skyClose();
        henClose();
        fpsClose();
        closeServices();
    }
    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        if (g_barMode) return initially<BarGui>();
        return initially<MonitorGui>();
    }
};

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (std::strcmp(argv[i], kBarArg) == 0) g_barMode = true;
    if (g_barMode) {
        // the frame size is read when the renderer starts
        ult::DefaultFramebufferWidth = kBarFbW;
        ult::DefaultFramebufferHeight = kBarFbH;
    }
    return tsl::loop<MonitorOverlay>(argc, argv);
}
