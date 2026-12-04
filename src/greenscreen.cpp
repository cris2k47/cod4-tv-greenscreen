// greenscreen.cpp - Call of Duty 4 multiplayer (iw3mp.exe 1.7): turns the screens of the TVs and
// monitors placed in the stock MP maps into a flat chroma-key green, toggled from the console with
//
//     tv_greenscreen            toggle
//     tv_greenscreen on | off   (or 1 | 0)
//
// How it works: every screen material gets a private copy of its technique set in which each
// colour technique has one extra pass. That pass reuses the original vertex shader (so it lands
// exactly on the same pixels, depth-equal) and a generated pixel shader that outputs pure green -
// either over the whole surface (screen-only materials) or only inside the screen's rectangle in
// texture space (materials whose texture also covers the TV casing). Turning the effect off just
// points the material back at its original technique set.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "psgen.h"

namespace {

// ===================================================================== iw3mp.exe 1.7 addresses
// All of these are checked against kSignatures before anything is touched.
constexpr uintptr_t ADDR_DX_DEVICE     = 0x0CC9A408; // IDirect3DDevice9* dx.device
constexpr uintptr_t ADDR_CMD_FUNCTIONS = 0x01410B3C; // cmd_function_s* cmd_functions
constexpr uintptr_t ADDR_CMD_NESTING   = 0x01410B40; // int cmd_args.nesting
constexpr uintptr_t ADDR_CMD_ARGC      = 0x01410B84; // int cmd_args.argc[8]
constexpr uintptr_t ADDR_CMD_ARGV      = 0x01410BA4; // const char** cmd_args.argv[8]
constexpr uintptr_t FN_COM_PRINTF      = 0x004FCBC0; // void Com_Printf(int channel, const char* fmt, ...)
constexpr uintptr_t FN_DB_ENUM_FF      = 0x00489120; // DB_EnumXAssets_FastFile(type, cb, data, includeOverride)
constexpr uintptr_t FN_CBUF_EXECUTE    = 0x004F9280; // Cbuf_Execute(localClientNum, controllerIndex)
constexpr uintptr_t FN_R_SHUTDOWN_D3D  = 0x005F4D40; // R_ShutdownDirect3D()
constexpr uintptr_t SITE_FRAME         = 0x005000AB; // Com_Frame: call Cbuf_Execute
constexpr uintptr_t SITE_SHUTDOWN      = 0x005F508D; // R_Shutdown: call R_ShutdownDirect3D

constexpr int ASSET_TYPE_MATERIAL = 4;
constexpr int TECHNIQUE_COUNT = 34;
constexpr int FIRST_COLOR_TECHNIQUE = 4;   // "unlit"
constexpr int LAST_COLOR_TECHNIQUE = 25;   // "fakelight view" (shadow-cookie / debug ones are left alone)

// GfxStateBits bits used for the green pass
constexpr uint32_t GFXS0_BLEND_RGB_MASK   = 0x000007FF;
constexpr uint32_t GFXS0_BLEND_ALPHA_MASK = 0x07FF0000;
constexpr uint32_t GFXS0_ATEST_DISABLE    = 0x00000800;
constexpr uint32_t GFXS0_ATEST_MASK       = 0x00003000;
constexpr uint32_t GFXS0_COLORWRITE_RGB   = 0x08000000;
constexpr uint32_t GFXS1_DEPTHWRITE       = 0x00000001;
constexpr uint32_t GFXS1_DEPTHTEST_DISABLE= 0x00000002;
constexpr uint32_t GFXS1_DEPTHTEST_MASK   = 0x0000000C;
constexpr uint32_t GFXS1_DEPTHTEST_LESS   = 0x00000004;
constexpr uint32_t GFXS1_DEPTHTEST_LEQUAL = 0x0000000C;

struct MaterialPixelShader {
    const char* name;
    IDirect3DPixelShader9* ps;
    const DWORD* program;
    uint16_t programSize;          // dwords
    uint16_t loadForRenderer;
};
struct MaterialPass {
    void* vertexDecl;
    void* vertexShader;
    MaterialPixelShader* pixelShader;
    uint8_t perPrimArgCount, perObjArgCount, stableArgCount, customSamplerFlags;
    void* args;
};
struct MaterialTechnique {
    const char* name;
    uint16_t flags;
    uint16_t passCount;
    MaterialPass passArray[1];     // passCount entries
};
struct MaterialTechniqueSet {
    const char* name;
    uint8_t worldVertFormat, hasBeenUploaded, unused[2];
    MaterialTechniqueSet* remappedTechniqueSet;
    MaterialTechnique* techniques[TECHNIQUE_COUNT];
};
struct GfxStateBits { uint32_t loadBits[2]; };
struct Material {
    const char* name;
    uint8_t gameFlags, sortKey, textureAtlasRowCount, textureAtlasColumnCount;
    uint32_t drawSurf[2];
    uint32_t surfaceTypeBits;
    uint16_t hashIndex, pad0;
    uint8_t stateBitsEntry[TECHNIQUE_COUNT];
    uint8_t textureCount, constantCount, stateBitsCount, stateFlags, cameraRegion, pad1;
    MaterialTechniqueSet* techniqueSet;
    void* textureTable;
    void* constantTable;
    GfxStateBits* stateBitsTable;
};
struct cmd_function_s {
    cmd_function_s* next;
    const char* name;
    const char* autoCompleteDir;
    const char* autoCompleteExt;
    void (__cdecl* function)();
};
static_assert(sizeof(MaterialPixelShader) == 0x10, "layout");
static_assert(sizeof(MaterialPass) == 0x14, "layout");
static_assert(offsetof(MaterialTechnique, passArray) == 0x08, "layout");
static_assert(sizeof(MaterialTechniqueSet) == 0x94, "layout");
static_assert(offsetof(Material, stateBitsEntry) == 0x18, "layout");
static_assert(offsetof(Material, stateBitsCount) == 0x3C, "layout");
static_assert(offsetof(Material, techniqueSet) == 0x40, "layout");
static_assert(offsetof(Material, stateBitsTable) == 0x4C, "layout");
static_assert(sizeof(Material) == 0x50, "layout");

typedef void (__cdecl* Com_Printf_t)(int channel, const char* fmt, ...);
typedef void (__cdecl* EnumCallback_t)(void* asset, void* data);
typedef void (__cdecl* DB_EnumXAssets_t)(int type, EnumCallback_t cb, void* data, int includeOverride);
#define Print(...) reinterpret_cast<Com_Printf_t>(FN_COM_PRINTF)(0, __VA_ARGS__)

// ===================================================================== which screens turn green
// rect = true:  only the part of the texture inside [u0,u1] x [v0,v1] (the glass) turns green.
//               The rectangles come from the screen vertices of the stock models.
// rect = false: the material is only used for screens, so all of it turns green.
struct Target { const char* name; bool rect; float u0, v0, u1, v1; };
const Target kTargets[] = {
    {"mc/mtl_television1",              true,  0.09436f, 0.59570f, 0.45508f, 0.87158f}, // com_tv1 (Crash, Crossfire, Cargoship)
    {"mc/mtl_television2",              true,  0.10577f, 0.59570f, 0.48022f, 0.87158f}, // com_tv2 (Crossfire, Farm, Showdown)
    {"mc/mtl_widescreen_monitor",       true,  0.02695f, 0.02731f, 0.54297f, 0.46143f}, // flat-panel monitors (Vacant, Broadcast)
    {"mc/mtl_video_monitor",            true,  0.43140f, 0.09640f, 0.64990f, 0.52640f}, // broadcast video monitors
    {"mc/mtl_computer2",                true,  0.03397f, 0.03506f, 0.33008f, 0.41382f}, // CRT computer monitors
    {"mc/mtl_tv_testpattern",           false, 0, 0, 0, 0},                             // test-pattern TV screens
    {"mc/mtl_news_ticker_video_screen", false, 0, 0, 0, 0},                             // Broadcast video wall
    {"mc/mtl_desktop_wallpaper",        false, 0, 0, 0, 0},                             // switched-on monitors
    {"mc/mtl_cs_monitorscreen1",        false, 0, 0, 0, 0},                             // Cargoship bridge monitors
    {"mc/mtl_cs_radarscreen01",         false, 0, 0, 0, 0},                             // Cargoship radar screens
    {"mc/mtl_cs_radarscreen02",         false, 0, 0, 0, 0},
};

// ===================================================================== state
struct GreenShader {               // one generated pixel shader, shared by every pass that needs it
    MaterialPixelShader mps;       // the engine reads ps through this
    std::vector<DWORD> code;
};
struct ClonedTechnique {
    MaterialTechnique* tech;       // our copy: original passes + the green pass
    MaterialTechnique* source;
    uint16_t basePasses;           // original pass count
    GreenShader* shader;
};
struct Record {                    // one screen material of the loaded map(s)
    Material* mat;
    const Target* target;
    MaterialTechniqueSet* origSet;
    MaterialTechniqueSet* clone;   // null when the material could not be changed
    GfxStateBits* table;           // the state table the material uses (ours once patched)
    std::vector<ClonedTechnique> techs;
    int greenTechniques;
    const char* why;               // reason when clone is null
    bool seen, active;
};

uintptr_t g_exeEnd;
char g_logPath[MAX_PATH];
uintptr_t g_origFrameTarget, g_origShutdownTarget;
bool g_shutdownHooked;
bool g_commandAdded;
bool g_enabled, g_dirty, g_suspended;
IDirect3DDevice9* g_device;
DWORD g_lastScan;
int g_activeCount;
std::vector<GreenShader*> g_shaders;
std::vector<Record*> g_records;

// ===================================================================== helpers
void Log(const char* fmt, ...) {
    if (!g_logPath[0]) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > int(sizeof buf) - 3) n = int(sizeof buf) - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(h, buf, DWORD(n), &written, nullptr);
    CloseHandle(h);
}

bool Readable(uintptr_t addr, size_t len) {
    const uintptr_t end = addr + len;
    while (addr < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi)) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        addr = uintptr_t(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

bool InsideExe(uintptr_t a) { return a >= 0x400000 && a < g_exeEnd; }

// Byte patterns that pin down iw3mp.exe 1.7 and the struct offsets this file relies on.
struct Signature { uintptr_t addr; uint8_t len; uint8_t bytes[16]; bool mayBeHooked; const char* what; };
const Signature kSignatures[] = {
    {0x0042A950, 13, {0x8B,0x0D,0x40,0x0B,0x41,0x01,0x3B,0x04,0x8D,0x84,0x0B,0x41,0x01}, false, "Cmd_Argv nesting/argc"},
    {0x0042A95F,  7, {0x8B,0x0C,0x8D,0xA4,0x0B,0x41,0x01}, false, "Cmd_Argv argv"},
    {0x004F9950,  5, {0xA1,0x3C,0x0B,0x41,0x01}, false, "Cmd_FindCommand cmd_functions"},
    {0x005F4DB8,  5, {0xA1,0x08,0xA4,0xC9,0x0C}, false, "R_ShutdownDirect3D dx.device"},
    {0x005000A4,  8, {0xC6,0x05,0xBD,0xCE,0x10,0x01,0x01,0xE8}, false, "Com_Frame Cbuf_Execute call"},
    {0x005F5087,  7, {0x39,0x5C,0x24,0x14,0x74,0x0A,0xE8}, false, "R_Shutdown R_ShutdownDirect3D call"},
    {0x0064C52E, 13, {0x0F,0xB6,0x54,0x0A,0x18,0x03,0xD0,0x8B,0x41,0x4C,0x8B,0x34,0xD0}, false, "R_SetupPass state bits"},
    {0x0064C692,  3, {0x8B,0x73,0x08}, false, "R_SetupPass pass->pixelShader"},
    {0x0064C6A7,  3, {0x8B,0x4E,0x04}, false, "R_SetupPass pixelShader->ps"},
    {0x00489120, 10, {0x51,0x53,0x55,0x56,0x57,0x68,0xA4,0x01,0x0D,0x01}, true, "DB_EnumXAssets_FastFile"},
    {0x004FCBC0,  6, {0xB8,0x00,0x10,0x00,0x00,0xE8}, true, "Com_Printf"},
};

bool CheckSignatures(bool log) {
    for (const Signature& s : kSignatures) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(s.addr);
        if (!Readable(s.addr, s.len)) { if (log) Log("signature %s: address 0x%08X not readable", s.what, unsigned(s.addr)); return false; }
        if (memcmp(p, s.bytes, s.len) == 0) continue;
        if (s.mayBeHooked && p[0] == 0xE9) continue;   // prologue detoured by another client mod: still callable
        if (log) Log("signature %s at 0x%08X does not match (not iw3mp.exe 1.7?)", s.what, unsigned(s.addr));
        return false;
    }
    return true;
}

// Redirects the E8 call at site to hook; whatever it called before (the engine function, or another
// mod's hook of it) is stored in *original and called by the hook.
bool PatchCall(uintptr_t site, uintptr_t expected, void* hook, uintptr_t* original, const char* what) {
    uint8_t* p = reinterpret_cast<uint8_t*>(site);
    if (p[0] != 0xE8) { Log("hook %s: no call instruction at 0x%08X", what, unsigned(site)); return false; }
    int32_t rel;
    memcpy(&rel, p + 1, 4);
    const uintptr_t target = site + 5 + uintptr_t(intptr_t(rel));
    if (target == uintptr_t(hook)) return true;
    if (target != expected && InsideExe(target)) {
        Log("hook %s: call at 0x%08X goes to unexpected 0x%08X", what, unsigned(site), unsigned(target));
        return false;
    }
    *original = target;
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) { Log("hook %s: VirtualProtect failed", what); return false; }
    InterlockedExchange(reinterpret_cast<volatile LONG*>(p + 1), LONG(uintptr_t(hook) - (site + 5)));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    Log("hook %s installed at 0x%08X (previous target 0x%08X%s)", what, unsigned(site), unsigned(target),
        target == expected ? "" : ", another mod's hook - chained");
    return true;
}

const Target* FindTarget(const char* name) {
    if (strncmp(name, "mc/mtl_", 7) != 0) return nullptr;
    for (const Target& t : kTargets)
        if (strcmp(name, t.name) == 0) return &t;
    return nullptr;
}

// ===================================================================== pixel shaders
GreenShader* GetGreenShader(const MaterialPixelShader* orig, const Target& tg, const char** why) {
    std::vector<DWORD> src;
    if (orig->ps) {
        UINT size = 0;
        if (SUCCEEDED(orig->ps->GetFunction(nullptr, &size)) && size >= 8 && size % 4 == 0) {
            src.resize(size / 4);
            if (FAILED(orig->ps->GetFunction(src.data(), &size))) src.clear();
        }
    }
    if (src.empty() && orig->program && orig->programSize) src.assign(orig->program, orig->program + orig->programSize);
    if (src.empty()) { *why = "original pixel shader has no bytecode"; return nullptr; }

    psgen::Info info;
    if (tg.rect) {
        if (!psgen::Parse(reinterpret_cast<const uint32_t*>(src.data()), uint32_t(src.size()), info)) { *why = info.error; return nullptr; }
    } else {
        if (!psgen::IsSupportedVersion(src[0])) { *why = "not a ps_2_0/ps_3_0 shader"; return nullptr; }
        info.version = src[0];
    }
    uint32_t code[96];
    const uint32_t n = psgen::Build(info, tg.rect, tg.u0, tg.v0, tg.u1, tg.v1, code, 96);
    if (n > 96) { *why = "generated shader too large"; return nullptr; }

    for (GreenShader* g : g_shaders)
        if (g->code.size() == n && memcmp(g->code.data(), code, n * 4) == 0) return g;

    GreenShader* g = new GreenShader();
    g->code.assign(code, code + n);
    g->mps.name = "tv_greenscreen";
    g->mps.ps = nullptr;
    g->mps.program = g->code.data();
    g->mps.programSize = uint16_t(n);
    g->mps.loadForRenderer = orig->loadForRenderer;
    if (FAILED(g_device->CreatePixelShader(g->code.data(), &g->mps.ps)) || !g->mps.ps) {
        delete g;
        *why = "CreatePixelShader failed";
        return nullptr;
    }
    g_shaders.push_back(g);
    return g;
}

// The device is about to be destroyed: drop the green passes (our technique copies are ours to
// edit) and release our shaders. Materials themselves are not touched here, they may be gone.
void SuspendShaders() {
    for (Record* r : g_records)
        for (ClonedTechnique& c : r->techs) c.tech->passCount = c.basePasses;
    MemoryBarrier();
    for (GreenShader* g : g_shaders)
        if (g->mps.ps) { g->mps.ps->Release(); g->mps.ps = nullptr; }
    g_suspended = true;
}

void ResumeShaders() {
    for (GreenShader* g : g_shaders)
        if (!g->mps.ps && FAILED(g_device->CreatePixelShader(g->code.data(), &g->mps.ps))) g->mps.ps = nullptr;
    MemoryBarrier();
    for (Record* r : g_records)
        for (ClonedTechnique& c : r->techs)
            if (c.shader->mps.ps) c.tech->passCount = uint16_t(c.basePasses + 1);
    g_suspended = false;
}

// ===================================================================== materials
GfxStateBits GreenState(GfxStateBits s) {
    uint32_t b0 = s.loadBits[0], b1 = s.loadBits[1];
    b0 &= ~(GFXS0_BLEND_RGB_MASK | GFXS0_BLEND_ALPHA_MASK);       // opaque
    b0 = (b0 & ~GFXS0_ATEST_MASK) | GFXS0_ATEST_DISABLE;            // no alpha test
    b0 |= GFXS0_COLORWRITE_RGB;
    b1 &= ~GFXS1_DEPTHWRITE;                                        // same depth as the pass below it
    if (!(b1 & GFXS1_DEPTHTEST_DISABLE) && (b1 & GFXS1_DEPTHTEST_MASK) == GFXS1_DEPTHTEST_LESS)
        b1 = (b1 & ~GFXS1_DEPTHTEST_MASK) | GFXS1_DEPTHTEST_LEQUAL;
    GfxStateBits out;
    out.loadBits[0] = b0;
    out.loadBits[1] = b1;
    return out;
}

Record* BuildRecord(Material* m, const Target* tg) {
    Record* r = new Record();
    r->mat = m;
    r->target = tg;
    r->origSet = m->techniqueSet;
    r->clone = nullptr;
    r->table = m->stateBitsTable;
    r->greenTechniques = 0;
    r->why = nullptr;
    r->seen = r->active = false;

    MaterialTechniqueSet* set = m->techniqueSet;
    GfxStateBits* oldTable = m->stateBitsTable;
    const uint32_t oldCount = m->stateBitsCount;
    if (!set || !oldTable || !oldCount) { r->why = "material has no techniques"; return r; }
    MaterialTechniqueSet* eff = set->remappedTechniqueSet ? set->remappedTechniqueSet : set;

    struct Plan { int type; MaterialTechnique* tech; uint8_t entry; uint16_t passes; GreenShader* shader; };
    Plan plans[TECHNIQUE_COUNT];
    int planCount = 0;
    for (int t = FIRST_COLOR_TECHNIQUE; t <= LAST_COLOR_TECHNIQUE; ++t) {
        MaterialTechnique* tech = eff->techniques[t];
        const uint8_t entry = m->stateBitsEntry[t];
        if (!tech || entry == 0xFF || tech->passCount == 0 || tech->passCount > 16) continue;
        if (uint32_t(entry) + tech->passCount > oldCount) continue;
        if (!(oldTable[entry].loadBits[0] & GFXS0_COLORWRITE_RGB)) continue;   // not a colour pass
        const MaterialPixelShader* ps = tech->passArray[0].pixelShader;
        if (!ps) continue;
        const char* why = nullptr;
        GreenShader* g = GetGreenShader(ps, *tg, &why);
        if (!g) { r->why = why; continue; }
        plans[planCount++] = {t, tech, entry, tech->passCount, g};
    }
    if (!planCount) { if (!r->why) r->why = "no colour techniques"; return r; }

    // New state table = the old one (so every existing index still works) plus, per distinct
    // (entry, passCount), a block holding the original pass states followed by the green state.
    struct Block { uint8_t entry; uint16_t passes; uint32_t index; };
    Block blocks[TECHNIQUE_COUNT];
    int blockCount = 0;
    uint32_t newCount = oldCount;
    uint8_t newEntry[TECHNIQUE_COUNT];
    for (int i = 0; i < planCount; ++i) {
        int b = 0;
        while (b < blockCount && !(blocks[b].entry == plans[i].entry && blocks[b].passes == plans[i].passes)) ++b;
        if (b == blockCount) {
            blocks[blockCount++] = {plans[i].entry, plans[i].passes, newCount};
            newCount += plans[i].passes + 1u;
        }
        newEntry[plans[i].type] = uint8_t(blocks[b].index);
    }
    if (newCount >= 0xFF) { r->why = "state table too large"; return r; }

    GfxStateBits* table = static_cast<GfxStateBits*>(calloc(newCount, sizeof(GfxStateBits)));
    MaterialTechniqueSet* clone = static_cast<MaterialTechniqueSet*>(malloc(sizeof(MaterialTechniqueSet)));
    if (!table || !clone) { free(table); free(clone); r->why = "out of memory"; return r; }
    memcpy(table, oldTable, oldCount * sizeof(GfxStateBits));
    for (int b = 0; b < blockCount; ++b) {
        memcpy(&table[blocks[b].index], &oldTable[blocks[b].entry], blocks[b].passes * sizeof(GfxStateBits));
        table[blocks[b].index + blocks[b].passes] = GreenState(oldTable[blocks[b].entry]);
    }

    memcpy(clone, eff, sizeof(MaterialTechniqueSet));
    clone->remappedTechniqueSet = clone;
    for (int i = 0; i < planCount; ++i) {
        MaterialTechnique* copy = nullptr;
        for (const ClonedTechnique& c : r->techs)
            if (c.source == plans[i].tech && c.shader == plans[i].shader) { copy = c.tech; break; }
        if (!copy) {
            const uint16_t n = plans[i].passes;
            const size_t head = offsetof(MaterialTechnique, passArray);
            copy = static_cast<MaterialTechnique*>(malloc(head + (n + 1u) * sizeof(MaterialPass)));
            if (!copy) continue;
            memcpy(copy, plans[i].tech, head + n * sizeof(MaterialPass));
            copy->passArray[n] = plans[i].tech->passArray[0];          // same vertex shader + arguments
            copy->passArray[n].pixelShader = &plans[i].shader->mps;    // green
            copy->passCount = uint16_t(n + 1);
            r->techs.push_back({copy, plans[i].tech, n, plans[i].shader});
        }
        clone->techniques[plans[i].type] = copy;
        ++r->greenTechniques;
    }

    // Install the state table and entries first: they also serve the original techniques, so the
    // renderer (which runs on its own thread) sees a consistent material at every step.
    m->stateBitsTable = table;
    MemoryBarrier();
    m->stateBitsCount = uint8_t(newCount);
    for (int i = 0; i < planCount; ++i) m->stateBitsEntry[plans[i].type] = newEntry[plans[i].type];
    MemoryBarrier();
    r->table = table;
    r->clone = clone;
    return r;
}

Record* FindRecord(Material* m) {
    for (Record* r : g_records)
        if (r->mat == m) return r;
    return nullptr;
}

void RemoveRecord(Record* r) {
    // the Record and its copies are leaked on purpose: cheap, and never a dangling pointer
    for (size_t i = 0; i < g_records.size(); ++i)
        if (g_records[i] == r) { g_records.erase(g_records.begin() + ptrdiff_t(i)); return; }
}

void __cdecl EnumMaterial(void* asset, void*) {
    Material* m = static_cast<Material*>(asset);
    if (!m || !m->name) return;
    const Target* tg = FindTarget(m->name);
    if (!tg) return;

    Record* r = FindRecord(m);
    if (r) {
        const bool same = m->stateBitsTable == r->table &&
                          (m->techniqueSet == r->origSet || (r->clone && m->techniqueSet == r->clone));
        if (!same) { RemoveRecord(r); r = nullptr; }   // the material was reloaded (map change)
    }
    if (!r) {
        if (!g_enabled) return;
        r = BuildRecord(m, tg);
        g_records.push_back(r);
        if (r->clone) Log("%s: %d technique(s) get a green pass", m->name, r->greenTechniques);
        else Log("%s: left unchanged (%s)", m->name, r->why ? r->why : "?");
    }
    r->seen = true;
    if (!r->clone) { r->active = false; return; }
    if (g_enabled) {
        if (m->techniqueSet != r->clone) { MemoryBarrier(); m->techniqueSet = r->clone; }
        r->active = true;
    } else {
        if (m->techniqueSet == r->clone) m->techniqueSet = r->origSet;
        r->active = false;
    }
}

void Sync() {
    g_dirty = false;
    g_lastScan = GetTickCount();
    for (Record* r : g_records) r->seen = false;
    reinterpret_cast<DB_EnumXAssets_t>(FN_DB_ENUM_FF)(ASSET_TYPE_MATERIAL, &EnumMaterial, nullptr, 1);
    size_t w = 0;
    int active = 0;
    for (Record* r : g_records) {
        if (!r->seen) continue;                  // its map was unloaded
        g_records[w++] = r;
        if (r->active) ++active;
    }
    g_records.resize(w);
    g_activeCount = active;
}

// ===================================================================== console command
void __cdecl Cmd_GreenScreen() {
    const int nesting = *reinterpret_cast<int*>(ADDR_CMD_NESTING);
    if (nesting < 0 || nesting >= 8) return;
    const int argc = reinterpret_cast<int*>(ADDR_CMD_ARGC)[nesting];
    const char** argv = reinterpret_cast<const char***>(ADDR_CMD_ARGV)[nesting];
    const char* a = (argc > 1 && argv && argv[1]) ? argv[1] : "";

    if (!*a || !_stricmp(a, "toggle")) g_enabled = !g_enabled;
    else if (!strcmp(a, "1") || !_stricmp(a, "on")) g_enabled = true;
    else if (!strcmp(a, "0") || !_stricmp(a, "off")) g_enabled = false;
    else { Print("usage: tv_greenscreen [on | off | toggle]\n"); return; }

    g_dirty = true;
    if (g_device && !g_suspended) Sync();
    if (!g_enabled) { Print("tv_greenscreen OFF\n"); return; }
    if (!g_device) Print("tv_greenscreen ^2ON^7\n");
    else {
        int failed = 0;
        for (Record* r : g_records) if (!r->clone) ++failed;
        if (g_activeCount) Print("tv_greenscreen ^2ON^7: %d screen material%s keyed green\n", g_activeCount, g_activeCount == 1 ? "" : "s");
        else Print("tv_greenscreen ^2ON^7: no TV or monitor screens on this map (they turn green when you load one)\n");
        if (failed) Print("^3%d screen material%s could not be changed, see tv_greenscreen.log\n", failed, failed == 1 ? "" : "s");
    }
    if (!g_shutdownHooked) Print("^3warning: renderer shutdown hook not installed; avoid vid_restart while it is on^7\n");
}

cmd_function_s g_command = {nullptr, "tv_greenscreen", nullptr, nullptr, &Cmd_GreenScreen};

void AddCommand() {
    cmd_function_s** head = reinterpret_cast<cmd_function_s**>(ADDR_CMD_FUNCTIONS);
    for (cmd_function_s* c = *head; c; c = c->next)
        if (c == &g_command || (c->name && !strcmp(c->name, g_command.name))) return;
    g_command.next = *head;
    *head = &g_command;
    Log("console command tv_greenscreen registered");
}

// ===================================================================== hooks
void OnFrame() {
    if (!g_commandAdded) { AddCommand(); g_commandAdded = true; }
    IDirect3DDevice9* dev = *reinterpret_cast<IDirect3DDevice9* volatile*>(ADDR_DX_DEVICE);
    if (dev != g_device) {
        if (g_device && !g_suspended) { Log("renderer device changed while hooks were not notified"); SuspendShaders(); }
        g_device = dev;
    }
    if (!dev) return;
    if (g_suspended) ResumeShaders();
    if (g_dirty || ((g_enabled || g_activeCount) && GetTickCount() - g_lastScan >= 500)) Sync();
}

void OnDeviceShutdown() {
    if (!g_suspended) SuspendShaders();
    g_device = nullptr;
}

void __cdecl Hook_Frame(int localClientNum, int controllerIndex) {
    reinterpret_cast<void (__cdecl*)(int, int)>(g_origFrameTarget)(localClientNum, controllerIndex);
    OnFrame();
}

void __cdecl Hook_ShutdownDirect3D() {
    OnDeviceShutdown();
    reinterpret_cast<void (__cdecl*)()>(g_origShutdownTarget)();
}

DWORD WINAPI InitThread(void*) {
    // Wait until the renderer is up: by then CoD4X / other client mods have applied their own patches.
    for (int i = 0; i < 20 * 60 * 10; ++i) {
        if (*reinterpret_cast<void* volatile*>(ADDR_DX_DEVICE) && *reinterpret_cast<void* volatile*>(ADDR_CMD_FUNCTIONS)) break;
        Sleep(100);
    }
    Sleep(250);
    if (!CheckSignatures(true)) { Log("disabled"); return 0; }
    g_shutdownHooked = PatchCall(SITE_SHUTDOWN, FN_R_SHUTDOWN_D3D, reinterpret_cast<void*>(&Hook_ShutdownDirect3D), &g_origShutdownTarget, "renderer shutdown");
    if (!PatchCall(SITE_FRAME, FN_CBUF_EXECUTE, reinterpret_cast<void*>(&Hook_Frame), &g_origFrameTarget, "frame")) {
        Log("disabled: could not hook the frame");
        return 0;
    }
    Log("ready - use the console command tv_greenscreen");
    return 0;
}

bool IsTargetGame() {
    const uintptr_t base = uintptr_t(GetModuleHandleA(nullptr));
    if (base != 0x400000 || !Readable(base, 0x400)) return false;
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (!Readable(uintptr_t(nt), sizeof *nt) || nt->Signature != IMAGE_NT_SIGNATURE) return false;
    g_exeEnd = base + nt->OptionalHeader.SizeOfImage;
    if (g_exeEnd < 0x700000) return false;
    return CheckSignatures(false);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(instance);
    if (!IsTargetGame()) return TRUE;   // e.g. iw3sp.exe in the same folder: just be a d3d9 proxy

    // keep the module loaded for good, whatever loaded it
    HMODULE pinned;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCSTR>(&DllMain), &pinned);

    DWORD n = GetModuleFileNameA(nullptr, g_logPath, MAX_PATH);
    char* slash = (n && n < MAX_PATH) ? strrchr(g_logPath, '\\') : nullptr;
    if (slash && size_t(slash - g_logPath) + 20 < MAX_PATH) {
        strcpy(slash + 1, "tv_greenscreen.log");
        DeleteFileA(g_logPath);
    } else {
        g_logPath[0] = 0;
    }
    Log("tv_greenscreen loaded into iw3mp.exe 1.7");
    HANDLE t = CreateThread(nullptr, 0, &InitThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    return TRUE;
}
