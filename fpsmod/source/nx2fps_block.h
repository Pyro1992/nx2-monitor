// The block the in-game module (fpsmod) keeps at the start of its read-write data, and
// NX2 Monitor reads through kaiHEN's ro:dmnt. Shared by both; keep it plain C.
#pragma once
#include <stdint.h>

#define NX2FPS_MAGIC "NX2FPS01"
#define NX2FPS_VERSION 1

// status bits
#define NX2FPS_ATTACHED        (1u << 0)   // RO has the game's process handle
#define NX2FPS_NVN_FOUND       (1u << 1)   // nvnBootstrapLoader defined in a module
#define NX2FPS_NVN2_FOUND      (1u << 2)   // nvn2BootstrapLoader defined in a module
#define NX2FPS_PATCHED         (1u << 3)   // at least one import slot points at a wrapper
#define NX2FPS_GPA_SEEN        (1u << 4)   // the game asked for *DeviceGetProcAddress
#define NX2FPS_PRESENT_SEEN    (1u << 5)   // the game asked for *QueuePresentTexture
#define NX2FPS_PRESENTING      (1u << 6)   // a present went through the wrapper
#define NX2FPS_DIRECT_PRESENT  (1u << 7)   // a present import was patched directly

typedef struct Nx2FpsBlock {
    char magic[8] __attribute__((nonstring));   // NX2FPS_MAGIC, no NUL
    uint32_t version;         // NX2FPS_VERSION
    uint32_t status;          // NX2FPS_* bits
    uint64_t frames;          // presents since the game started
    uint64_t last_tick;       // system tick of the last present
    uint32_t fps_x100;        // presents per second over the last window, x100
    uint32_t frametime_us;    // mean time between presents in that window
    uint32_t frametime_max_us;// longest time between presents in that window
    uint32_t api;             // 1: nvn, 2: nvn2 (the last one presented)
    uint32_t patched_slots;   // import slots redirected
    uint32_t modules;         // modules seen
    uint32_t stage;           // test stage the module was built as (1-4)
    uint32_t bootstrap_calls; // calls through the bootstrap wrapper
    uint32_t gpa_calls;       // calls through the GetProcAddress wrapper
    uint32_t reserved[1];
} Nx2FpsBlock;
