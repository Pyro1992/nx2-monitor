// nx2fps: an in-game module that counts the frames a game presents, for NX2 Monitor.
//
// It is built in place of kaiHEN's attach module (sdmc:/kaihen/bin/attach/subsdk) and
// does that module's work too: LayeredFS adds it to every 64-bit Switch 2 game while
// [modules] attach = 1, and rtld runs its initializer after relocating the game's
// modules, before the game's main. It can also go to one game as exefs/subsdk9.
//
// What it changes in the game: the import slots (GOT entries) through which the game's
// modules call nvnBootstrapLoader / nvn2BootstrapLoader, and, if a module imports it
// directly, *QueuePresentTexture. The wrappers hand back wrappers for
// *DeviceGetProcAddress and *QueuePresentTexture; the present wrapper counts the frame
// and calls the real function with the same arguments. Nothing is drawn and nothing
// else is touched. Every structure is checked with svcQueryMemory before it is read,
// and a slot is only written when its page is writable: anything unexpected leaves
// the game as it was.
//
// The counts sit in Nx2FpsBlock, first in this module's data, where NX2 Monitor finds
// them through RO's ro:dmnt (by the magic at the start of the region).
//
// Built with -mbranch-protection=standard: a Switch 2 game's code runs with BTI, so the
// game's indirect calls into the wrappers need a landing pad (bti c / paciasp) at their
// start, or they fault (Zelda TotK crashed at its start without them).
//
// The attach part is kaiHEN's attach.c (GPL-2.0, ouncebrew); so is this file.
#include <string.h>
#include <switch/types.h>
#include <switch/result.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/sf/service.h>
#include <kaihen/protocol.h>
#include "nx2fps_block.h"

#define HIDDEN __attribute__((visibility("hidden")))

// Test stages, to find what hangs OoT (each does what the one before does, plus):
//   1: attach, find the modules and the NVN definitions; nothing is changed
//   2: point the bootstrap loader imports at a wrapper that only passes through
//   3: hand out the GetProcAddress wrapper (passes through as well)
//   4: hand out the present wrappers and count frames (the full module)
#ifndef NX2FPS_STAGE
#define NX2FPS_STAGE 4
#endif

/// rtld keeps its record of this module here; MOD0 points at it.
HIDDEN __attribute__((aligned(16))) u8 kaihenModuleObject[0x400];

/// First in the module's read-write data (module.ld), so it starts the region.
HIDDEN __attribute__((section(".data.nx2fps_block"), aligned(16), used))
volatile Nx2FpsBlock g_block = {
    .magic = NX2FPS_MAGIC,
    .version = NX2FPS_VERSION,
    .stage = NX2FPS_STAGE,
};

// ---------------------------------------------------------------- attach (kaiHEN)

extern Result nnSmInitialize(void) __asm__("_ZN2nn2sm10InitializeEv") __attribute__((weak));
extern void nnSmFinalize(void) __asm__("_ZN2nn2sm8FinalizeEv") __attribute__((weak));
extern Result nnSmGetServiceHandle(Handle* out, const char* name, size_t length)
    __asm__("_ZN2nn2sm16GetServiceHandleEPNS_3svc6HandleEPKcm") __attribute__((weak));

static Result openRo(Handle* out_session) {
    if (!nnSmInitialize || !nnSmFinalize || !nnSmGetServiceHandle)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    Result rc = nnSmInitialize();
    if (R_FAILED(rc))
        return rc;
    static const char Name[] = "ldr:ro";
    rc = nnSmGetServiceHandle(out_session, Name, sizeof(Name) - 1);
    nnSmFinalize();
    return rc;
}

static void attach(void) {
    Handle session = INVALID_HANDLE;
    if (R_FAILED(openRo(&session)))
        return;
    Service ro;
    serviceCreate(&ro, session);
    const u64 pid_placeholder = 0;
    const Result rc = serviceDispatchIn(&ro, KaihenRoCommand_AttachProcess, pid_placeholder,
        .in_send_pid = true,
        .in_num_handles = 1,
        .in_handles = {CUR_PROCESS_HANDLE});
    if (R_FAILED(rc))
        serviceClose(&ro);
    else
        g_block.status |= NX2FPS_ATTACHED;
}

// ---------------------------------------------------------------- frame counting

typedef u64 (*Fn8)(u64, u64, u64, u64, u64, u64, u64, u64);
typedef void* (*BootstrapFn)(const char*);
typedef void* (*GpaFn)(void*, const char*);

enum { ApiNvn = 0, ApiNvn2 = 1, ApiCount = 2 };

static BootstrapFn s_realBootstrap[ApiCount];
static GpaFn s_realGpa[ApiCount];
static Fn8 s_realPresent[ApiCount];

static u64 s_freq;
static u64 s_winStart, s_winFrames, s_winMax, s_last;

static void countFrame(int api) {
    const u64 now = armGetSystemTick();
    g_block.frames++;
    g_block.api = (u32)api + 1;
    g_block.status |= NX2FPS_PRESENTING;
    if (s_last) {
        const u64 dt = now - s_last;
        if (dt > s_winMax) s_winMax = dt;
    }
    s_last = now;
    g_block.last_tick = now;
    if (!s_winStart) {
        s_winStart = now;
        s_winFrames = 0;
        s_winMax = 0;
        return;
    }
    s_winFrames++;
    const u64 span = now - s_winStart;
    if (s_freq && span >= s_freq / 2) {   // a window of half a second
        g_block.fps_x100 = (u32)(s_winFrames * s_freq * 100 / span);
        g_block.frametime_us = (u32)(span * 1000000 / s_freq / s_winFrames);
        g_block.frametime_max_us = (u32)(s_winMax * 1000000 / s_freq);
        s_winStart = now;
        s_winFrames = 0;
        s_winMax = 0;
    }
}

// Through GetProcAddress / the bootstrap loader (the driver's function) ...
static u64 presentNvn(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h) {
    countFrame(ApiNvn);
    return s_realPresent[ApiNvn](a, b, c, d, e, f, g, h);
}
static u64 presentNvn2(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h) {
    countFrame(ApiNvn2);
    return s_realPresent[ApiNvn2](a, b, c, d, e, f, g, h);
}
static const Fn8 s_presentWrap[ApiCount] = {presentNvn, presentNvn2};

// ... and through an import of the exported symbol, which can be another address
static Fn8 s_realPresentImport[ApiCount];
static u64 presentNvnImport(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h) {
    countFrame(ApiNvn);
    return s_realPresentImport[ApiNvn](a, b, c, d, e, f, g, h);
}
static u64 presentNvn2Import(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g, u64 h) {
    countFrame(ApiNvn2);
    return s_realPresentImport[ApiNvn2](a, b, c, d, e, f, g, h);
}
static const Fn8 s_presentImportWrap[ApiCount] = {presentNvnImport, presentNvn2Import};

/// "nvnX" or "nvn2X" -> X, or NULL
static const char* stripPrefix(const char* name) {
    if (!name || name[0] != 'n' || name[1] != 'v' || name[2] != 'n') return NULL;
    return name[3] == '2' ? name + 4 : name + 3;
}

static void* gpaWrapped(int api, void* fn, const char* name);

static void* gpaNvn(void* device, const char* name) {
    g_block.gpa_calls++;
    return gpaWrapped(ApiNvn, s_realGpa[ApiNvn] ? s_realGpa[ApiNvn](device, name) : NULL, name);
}
static void* gpaNvn2(void* device, const char* name) {
    g_block.gpa_calls++;
    return gpaWrapped(ApiNvn2, s_realGpa[ApiNvn2] ? s_realGpa[ApiNvn2](device, name) : NULL, name);
}
static const GpaFn s_gpaWrap[ApiCount] = {gpaNvn, gpaNvn2};

/// What the game gets for a name, from the bootstrap loader or GetProcAddress.
static void* gpaWrapped(int api, void* fn, const char* name) {
    const char* base = stripPrefix(name);
    if (!fn || !base) return fn;
    if (NX2FPS_STAGE < 3) return fn;
    if (strcmp(base, "DeviceGetProcAddress") == 0) {
        g_block.status |= NX2FPS_GPA_SEEN;
        if (!s_realGpa[api] || s_realGpa[api] == (GpaFn)fn) {
            s_realGpa[api] = (GpaFn)fn;
            return (void*)s_gpaWrap[api];
        }
        return fn;   // a different device's function: left alone
    }
    if (strcmp(base, "QueuePresentTexture") == 0) {
        g_block.status |= NX2FPS_PRESENT_SEEN;
        if (NX2FPS_STAGE < 4) return fn;
        if (!s_realPresent[api] || s_realPresent[api] == (Fn8)fn) {
            s_realPresent[api] = (Fn8)fn;
            return (void*)s_presentWrap[api];
        }
        return fn;
    }
    return fn;
}

static void* bootstrapNvn(const char* name) {
    g_block.bootstrap_calls++;
    return gpaWrapped(ApiNvn, s_realBootstrap[ApiNvn](name), name);
}
static void* bootstrapNvn2(const char* name) {
    g_block.bootstrap_calls++;
    return gpaWrapped(ApiNvn2, s_realBootstrap[ApiNvn2](name), name);
}

// ---------------------------------------------------------------- the game's modules

typedef struct { u32 st_name; u8 st_info, st_other; u16 st_shndx; u64 st_value, st_size; } Sym;
typedef struct { u64 r_offset, r_info; s64 r_addend; } Rela;
typedef struct { s64 d_tag; u64 d_val; } Dyn;

#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_JMPREL 23
#define DT_GNU_HASH 0x6ffffef5
#define R_AARCH64_ABS64 257
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026

typedef struct {
    u64 base, end;          // the module's mapped range
    const Sym* sym;
    u32 nsym;
    const char* str;
    u64 strsz;
    const Rela* rela;
    u64 relasz;
    const Rela* jmprel;
    u64 jmprelsz;
} Module;

#define MAX_MODULES 16
static Module s_mods[MAX_MODULES];
static int s_nmods;

/// [addr, addr + size) lies in readable memory of one mapping
static bool readable(u64 addr, u64 size) {
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return false;
    if (!(mi.perm & Perm_R)) return false;
    return addr + size <= mi.addr + mi.size && addr + size >= addr;
}

static bool writable(u64 addr, u64 size) {
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return false;
    if ((mi.perm & Perm_Rw) != Perm_Rw) return false;
    return addr + size <= mi.addr + mi.size;
}

static u64 ptrOf(const Module* m, u64 v) {
    return v >= m->base ? v : m->base + v;   // offsets as linked, or already absolute
}

static u32 gnuHashCount(const Module* m, u64 gh) {
    if (!readable(gh, 16)) return 0;
    const u32* h = (const u32*)gh;
    const u32 nbuckets = h[0], symoffset = h[1], bloom = h[2];
    const u64* bl = (const u64*)(h + 4);
    const u32* buckets = (const u32*)(bl + bloom);
    const u32* chain = buckets + nbuckets;
    if (!readable((u64)buckets, (u64)nbuckets * 4)) return 0;
    u32 last = 0;
    for (u32 i = 0; i < nbuckets; i++)
        if (buckets[i] > last) last = buckets[i];
    if (last < symoffset) return symoffset;
    while (readable((u64)&chain[last - symoffset], 4) && !(chain[last - symoffset] & 1)) last++;
    (void)m;
    return last + 1;
}

static bool parseModule(u64 base, u64 end, Module* m) {
    memset(m, 0, sizeof(*m));
    m->base = base;
    m->end = end;
    if (!readable(base, 8)) return false;
    const u32 mod0Off = *(const u32*)(base + 4);
    const u64 mod0 = base + mod0Off;
    if (mod0Off == 0 || !readable(mod0, 8) || memcmp((const void*)mod0, "MOD0", 4) != 0) return false;
    const s32 dynOff = *(const s32*)(mod0 + 4);
    const Dyn* dyn = (const Dyn*)(mod0 + dynOff);
    u64 hash = 0, gnuhash = 0;
    for (int i = 0; i < 128; i++) {
        if (!readable((u64)&dyn[i], sizeof(Dyn))) return false;
        const Dyn d = dyn[i];
        if (d.d_tag == DT_NULL) break;
        switch (d.d_tag) {
            case DT_SYMTAB: m->sym = (const Sym*)ptrOf(m, d.d_val); break;
            case DT_STRTAB: m->str = (const char*)ptrOf(m, d.d_val); break;
            case DT_STRSZ: m->strsz = d.d_val; break;
            case DT_RELA: m->rela = (const Rela*)ptrOf(m, d.d_val); break;
            case DT_RELASZ: m->relasz = d.d_val; break;
            case DT_JMPREL: m->jmprel = (const Rela*)ptrOf(m, d.d_val); break;
            case DT_PLTRELSZ: m->jmprelsz = d.d_val; break;
            case DT_HASH: hash = ptrOf(m, d.d_val); break;
            case DT_GNU_HASH: gnuhash = ptrOf(m, d.d_val); break;
            default: break;
        }
    }
    if (!m->sym || !m->str || !m->strsz || !readable((u64)m->str, m->strsz)) return false;
    if (hash && readable(hash, 8)) m->nsym = ((const u32*)hash)[1];
    else if (gnuhash) m->nsym = gnuHashCount(m, gnuhash);
    if (m->nsym && !readable((u64)m->sym, (u64)m->nsym * sizeof(Sym))) m->nsym = 0;
    if (m->rela && !readable((u64)m->rela, m->relasz)) m->rela = NULL;
    if (m->jmprel && !readable((u64)m->jmprel, m->jmprelsz)) m->jmprel = NULL;
    return true;
}

static const char* symName(const Module* m, u32 idx) {
    if (idx >= m->nsym) return NULL;
    const u32 off = m->sym[idx].st_name;
    return off < m->strsz ? m->str + off : NULL;
}

/// The modules mapped in this process: each starts a CodeStatic read-execute region.
static void findModules(void) {
    // the heap, alias and stack regions hold no module: each is passed in one step
    u64 skip[3][2] = {{0, 0}, {0, 0}, {0, 0}};
    static const u32 kinds[3][2] = {{InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
                                    {InfoType_AliasRegionAddress, InfoType_AliasRegionSize},
                                    {InfoType_StackRegionAddress, InfoType_StackRegionSize}};
    for (int i = 0; i < 3; i++) {
        u64 a = 0, sz = 0;
        if (R_SUCCEEDED(svcGetInfo(&a, kinds[i][0], CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&sz, kinds[i][1], CUR_PROCESS_HANDLE, 0))) {
            skip[i][0] = a;
            skip[i][1] = a + sz;
        }
    }
    u64 addr = 0;
    s_nmods = 0;
    for (int guard = 0; guard < 4096 && s_nmods < MAX_MODULES; guard++) {
        for (int i = 0; i < 3; i++)
            if (skip[i][1] > skip[i][0] && addr >= skip[i][0] && addr < skip[i][1]) addr = skip[i][1];
        if (addr == 0 && guard) break;
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) break;
        // A module's text: read-execute, whatever state the kernel calls it (the
        // Switch 2's may differ from Switch 1's CodeStatic). parseModule checks MOD0.
        if ((mi.perm & 7) == Perm_Rx && mi.type != MemType_Unmapped) {
            // the module's whole range: its text, then rodata and data, up to the next gap
            u64 end = mi.addr + mi.size;
            for (int j = 0; j < 8; j++) {
                MemoryInfo n;
                if (R_FAILED(svcQueryMemory(&n, &pi, end))) break;
                if (n.type == MemType_Unmapped || (n.perm & 7) == Perm_None) break;
                if ((n.perm & 7) == Perm_Rx) break;   // the next module's text, mapped right after
                if ((n.perm & Perm_X) || n.size > 0x40000000) break;
                end = n.addr + n.size;
            }
            if (parseModule(mi.addr, end, &s_mods[s_nmods])) s_nmods++;
            addr = end;
        } else {
            const u64 next = mi.addr + mi.size;
            if (next <= addr) break;
            addr = next;
        }
    }
    g_block.modules = (u32)s_nmods;
}

static int moduleOf(u64 addr) {
    for (int i = 0; i < s_nmods; i++)
        if (s_mods[i].base <= addr && addr < s_mods[i].end) return i;
    return -1;
}

/// The address a module (not @p self) defines @p name at, or 0; counts the definitions
static u64 findDefinition(const char* name, u64 self, u32* count, int* module) {
    u64 first = 0;
    if (count) *count = 0;
    for (int i = 0; i < s_nmods; i++) {
        const Module* m = &s_mods[i];
        if (m->base <= self && self < m->end) continue;
        for (u32 s = 1; s < m->nsym; s++) {
            const Sym* sym = &m->sym[s];
            if (sym->st_shndx == 0 || sym->st_value == 0) continue;
            const char* n = symName(m, s);
            if (n && strcmp(n, name) == 0) {
                if (count) (*count)++;
                if (!first) {
                    first = m->base + sym->st_value;
                    if (module) *module = i;
                }
                break;
            }
        }
    }
    return first;
}

static void noteSlot(int mod, u32 type, u64 slot, s64 addend, u64 value, u8 flags) {
    g_block.slot_count++;
    const u32 i = g_block.slot_used;
    if (i >= sizeof(g_block.slots) / sizeof(g_block.slots[0])) return;
    volatile Nx2FpsSlot* e = &g_block.slots[i];
    const int vm = moduleOf(value);
    e->module = (u8)mod;
    e->type = type == R_AARCH64_ABS64 ? 1 : type == R_AARCH64_GLOB_DAT ? 2 : 3;
    e->flags = flags;
    e->value_module = vm < 0 ? 0xff : (u8)vm;
    e->offset = (u32)(slot - s_mods[mod].base);
    e->addend = addend;
    e->value_offset = vm < 0 ? value : value - s_mods[vm].base;
    g_block.slot_used = i + 1;
}

/// Looks at every import slot of @p name in modules other than this one and notes it.
/// With @p to, points the GLOB_DAT / JUMP_SLOT slots outside the defining module whose
/// value is @p real at @p to. Returns the slots changed.
static u32 patchImports(const char* name, u64 real, u64 to, u64 self, u8 kind) {
    const int defMod = moduleOf(real);
    u32 count = 0;
    for (int i = 0; i < s_nmods; i++) {
        const Module* m = &s_mods[i];
        if (m->base <= self && self < m->end) continue;
        const Rela* tables[2] = {m->rela, m->jmprel};
        const u64 sizes[2] = {m->relasz, m->jmprelsz};
        for (int t = 0; t < 2; t++) {
            if (!tables[t]) continue;
            const u64 n = sizes[t] / sizeof(Rela);
            for (u64 r = 0; r < n; r++) {
                const u32 type = (u32)tables[t][r].r_info;
                const u32 symIdx = (u32)(tables[t][r].r_info >> 32);
                if (type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_ABS64)
                    continue;
                if (symIdx == 0) continue;
                const char* n2 = symName(m, symIdx);
                if (!n2 || strcmp(n2, name) != 0) continue;
                const u64 slot = m->base + tables[t][r].r_offset;
                if (!readable(slot, 8)) continue;
                const u64 value = *(volatile u64*)slot;
                u8 flags = kind;
                if (value == real) flags |= NX2FPS_SLOT_IS_DEF;
                if (writable(slot, 8)) flags |= NX2FPS_SLOT_WRITABLE;
                if (i == defMod) flags |= NX2FPS_SLOT_IN_DEF_MOD;
                if (moduleOf(value) == i) flags |= NX2FPS_SLOT_LAZY;
                const bool ok = to && type != R_AARCH64_ABS64 && i != defMod &&
                                (flags & NX2FPS_SLOT_IS_DEF) && (flags & NX2FPS_SLOT_WRITABLE);
                if (ok) {
                    *(volatile u64*)slot = to;
                    flags |= NX2FPS_SLOT_PATCHED;
                    count++;
                }
                noteSlot(i, type, slot, tables[t][r].r_addend, value, flags);
            }
        }
    }
    return count;
}

static void hook(void) {
    s_freq = armGetSystemTickFreq();
    findModules();
    const u64 self = (u64)&hook;

    static const char* const kBootstrap[ApiCount] = {"nvnBootstrapLoader", "nvn2BootstrapLoader"};
    static const char* const kPresent[ApiCount] = {"nvnQueuePresentTexture", "nvn2QueuePresentTexture"};
    static const BootstrapFn kBootWrap[ApiCount] = {bootstrapNvn, bootstrapNvn2};
    static const u32 kFound[ApiCount] = {NX2FPS_NVN_FOUND, NX2FPS_NVN2_FOUND};
    static const u8 kApiFlag[ApiCount] = {0, NX2FPS_SLOT_NVN2};

    u32 patched = 0;
    for (int api = 0; api < ApiCount; api++) {
        u32 defs = 0;
        int defMod = -1;
        const u64 real = findDefinition(kBootstrap[api], self, &defs, &defMod);
        if (real) {
            g_block.status |= kFound[api];
            if (!g_block.def_count) {
                g_block.def_count = defs;
                g_block.def_module = (u32)defMod;
                g_block.def_offset = real - s_mods[defMod].base;
            }
            s_realBootstrap[api] = (BootstrapFn)real;
            patched += patchImports(kBootstrap[api], real, NX2FPS_STAGE >= 2 ? (u64)kBootWrap[api] : 0,
                                    self, kApiFlag[api]);
        }
        // a module that imports the present function itself
        const u64 present = findDefinition(kPresent[api], self, NULL, NULL);
        if (present) {
            s_realPresentImport[api] = (Fn8)present;
            const u32 n = patchImports(kPresent[api], present,
                                       NX2FPS_STAGE >= 4 ? (u64)s_presentImportWrap[api] : 0, self,
                                       kApiFlag[api] | NX2FPS_SLOT_PRESENT);
            if (n) g_block.status |= NX2FPS_DIRECT_PRESENT;
            patched += n;
        }
    }
    g_block.patched_slots = patched;
    if (patched) g_block.status |= NX2FPS_PATCHED;
}

/// rtld runs this (DT_INIT) after it relocated the game's modules, before the game's main.
HIDDEN void nx2fpsInit(void) {
    attach();
    hook();
}
