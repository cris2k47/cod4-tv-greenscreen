// psgen.h - builds the "green screen" pixel shader for a CoD4 material pass.
//
// Given the original pixel shader of a pass (D3D9 ps_2_0 / ps_3_0 bytecode), this finds the
// texture-coordinate input used to sample the material's colour map, then emits a tiny shader:
//
//   whole-material mode:   oC0 = (0, 1, 0, 1)
//   rectangle mode:        discard the pixel unless u0 <= uv.x <= u1 and v0 <= uv.y <= v1,
//                          otherwise oC0 = (0, 1, 0, 1)
//
// The shader is drawn as an extra pass on top of the original ones, so only the screen part of a
// TV texture turns green and the casing keeps its normal look.
//
// Header-only and free of Windows/D3D dependencies so the offline test harness can use it too.
#pragma once
#include <stdint.h>
#include <string.h>

namespace psgen {

enum : uint32_t {
    OP_MOV = 0x01, OP_ADD = 0x02, OP_DCL = 0x1F, OP_TEXKILL = 0x41, OP_TEX = 0x42, OP_DEF = 0x51,
    OP_COMMENT = 0xFFFE, OP_END = 0xFFFF,
};
enum : uint32_t { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_TEXTURE = 3, RT_COLOROUT = 8, RT_SAMPLER = 10 };

inline uint32_t RegType(uint32_t t) { return ((t >> 28) & 7u) | ((t >> 8) & 0x18u); }
inline uint32_t RegNum(uint32_t t) { return t & 0x7FFu; }
inline uint32_t Reg(uint32_t type, uint32_t num) { return 0x80000000u | ((type & 7u) << 28) | ((type & 0x18u) << 8) | (num & 0x7FFu); }
inline uint32_t Dst(uint32_t type, uint32_t num, uint32_t mask) { return Reg(type, num) | ((mask & 0xFu) << 16); }
inline uint32_t Src(uint32_t type, uint32_t num, uint32_t swizzle, bool negate) { return Reg(type, num) | ((swizzle & 0xFFu) << 16) | (negate ? 0x01000000u : 0u); }
inline uint32_t Replicate(uint32_t c) { return c | (c << 2) | (c << 4) | (c << 6); }
inline uint32_t FloatBits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
const uint32_t SWZ_IDENTITY = 0xE4;

struct Info {
    uint32_t version = 0;          // copied into the generated shader
    int colorSampler = -1;         // sampler register of "colorMapSampler" (from the constant table)
    bool haveCoord = false;        // a texcoord input was found (needed for rectangle mode)
    uint32_t coordType = 0, coordNum = 0;
    uint32_t swzU = 0, swzV = 1;   // components of the input register that hold u and v
    uint32_t dcl[3] = {0, 0, 0};   // the original dcl instruction for that input
    const char* error = nullptr;
};

inline bool IsSupportedVersion(uint32_t v) {
    if ((v & 0xFFFF0000u) != 0xFFFF0000u) return false;   // pixel shader?
    const uint32_t major = (v >> 8) & 0xFF;
    return major == 2 || major == 3;
}

// ctab points just past the 'CTAB' fourcc; all offsets inside are byte offsets from there.
inline int FindSampler(const uint32_t* ctab, uint32_t dwords, const char* name) {
    const uint8_t* base = reinterpret_cast<const uint8_t*>(ctab);
    const uint64_t bytes = uint64_t(dwords) * 4;
    if (bytes < 28) return -1;
    const uint32_t count = ctab[3], infoOff = ctab[4];
    if (uint64_t(infoOff) + uint64_t(count) * 20 > bytes) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* ci = base + infoOff + i * 20;
        uint32_t nameOff; uint16_t regSet, regIndex;
        memcpy(&nameOff, ci, 4); memcpy(&regSet, ci + 4, 2); memcpy(&regIndex, ci + 6, 2);
        if (nameOff >= bytes) continue;
        const char* s = reinterpret_cast<const char*>(base + nameOff);
        const size_t room = size_t(bytes - nameOff);
        size_t len = 0; while (len < room && s[len]) ++len;
        if (len == room) continue;
        if (regSet == 3 /*D3DXRS_SAMPLER*/ && strcmp(s, name) == 0) return regIndex;
    }
    return -1;
}

// Fills info for rectangle mode. Returns false (with info.error) when the shader does not sample
// its colour map straight from an interpolated texture coordinate.
inline bool Parse(const uint32_t* code, uint32_t count, Info& info) {
    if (count < 2 || !IsSupportedVersion(code[0])) { info.error = "not a ps_2_0/ps_3_0 shader"; return false; }
    info.version = code[0];
    const uint32_t major = (code[0] >> 8) & 0xFF;

    struct Dcl { uint32_t t0, t1, t2; } dcls[32];
    int dclCount = 0;
    bool ended = false;
    for (uint32_t i = 1; i < count;) {
        const uint32_t t = code[i], op = t & 0xFFFF;
        if (t == 0x0000FFFFu) { ended = true; break; }
        if (op == OP_COMMENT) {
            const uint32_t len = (t >> 16) & 0x7FFF;
            if (i + 1 + len > count) { info.error = "bad comment block"; return false; }
            if (len >= 1 && code[i + 1] == 0x42415443u /*'CTAB'*/ && info.colorSampler < 0)
                info.colorSampler = FindSampler(code + i + 2, len - 1, "colorMapSampler");
            i += 1 + len;
            continue;
        }
        const uint32_t len = (t >> 24) & 0xF;
        if (i + 1 + len > count) { info.error = "truncated instruction"; return false; }
        if (op == OP_DCL && len == 2 && dclCount < 32) dcls[dclCount++] = {t, code[i + 1], code[i + 2]};
        i += 1 + len;
    }
    if (!ended) { info.error = "missing end token"; return false; }

    const uint32_t sampler = info.colorSampler >= 0 ? uint32_t(info.colorSampler) : 0u;
    for (uint32_t i = 1; i < count;) {
        const uint32_t t = code[i], op = t & 0xFFFF;
        if (t == 0x0000FFFFu) break;
        if (op == OP_COMMENT) { i += 1 + ((t >> 16) & 0x7FFF); continue; }
        const uint32_t len = (t >> 24) & 0xF;
        if (op == OP_TEX && len >= 3) {
            const uint32_t coord = code[i + 2], samp = code[i + 3];
            if (RegType(samp) == RT_SAMPLER && RegNum(samp) == sampler) {
                if ((t >> 16) & 0xFF) { info.error = "colour map uses texldp/texldb"; return false; }
                if ((coord >> 24) & 0xF) { info.error = "colour map coordinate has a modifier"; return false; }
                if (coord & 0x2000) { info.error = "colour map coordinate is relative-addressed"; return false; }
                const uint32_t rt = RegType(coord);
                if (!((major == 2 && rt == RT_TEXTURE) || (major == 3 && rt == RT_INPUT))) {
                    info.error = "colour map coordinate is computed in the shader";
                    return false;
                }
                const uint32_t swz = (coord >> 16) & 0xFF;
                info.swzU = swz & 3; info.swzV = (swz >> 2) & 3;
                info.coordType = rt; info.coordNum = RegNum(coord);
                for (int k = 0; k < dclCount; ++k) {
                    const uint32_t d = dcls[k].t2;
                    if (RegType(d) != rt || RegNum(d) != info.coordNum) continue;
                    const uint32_t mask = (d >> 16) & 0xF;
                    if (!(mask & (1u << info.swzU)) || !(mask & (1u << info.swzV))) {
                        info.error = "coordinate components are not declared";
                        return false;
                    }
                    info.dcl[0] = dcls[k].t0; info.dcl[1] = dcls[k].t1; info.dcl[2] = d;
                    info.haveCoord = true;
                    return true;
                }
                info.error = "no dcl for the colour map coordinate";
                return false;
            }
        }
        i += 1 + len;
    }
    info.error = "colour map is never sampled";
    return false;
}

// Writes the replacement shader into out (capacity cap dwords) and returns its length in dwords
// (a result larger than cap means it did not fit). Rectangle mode requires info.haveCoord.
inline uint32_t Build(const Info& in, bool rect, float u0, float v0, float u1, float v1, uint32_t* out, uint32_t cap) {
    uint32_t k = 0;
    auto put = [&](uint32_t v) { if (k < cap) out[k] = v; ++k; };
    put(in.version);
    // def c31, 0, 1, 0, 1   (the key colour: pure green, alpha 1)
    put(OP_DEF | (5u << 24)); put(Dst(RT_CONST, 31, 0xF));
    put(FloatBits(0.f)); put(FloatBits(1.f)); put(FloatBits(0.f)); put(FloatBits(1.f));
    if (rect) {
        // def c30, -u0, -v0, u1, v1
        put(OP_DEF | (5u << 24)); put(Dst(RT_CONST, 30, 0xF));
        put(FloatBits(-u0)); put(FloatBits(-v0)); put(FloatBits(u1)); put(FloatBits(v1));
        put(in.dcl[0]); put(in.dcl[1]); put(in.dcl[2]);
        const uint32_t T = in.coordType, N = in.coordNum, C = Src(RT_CONST, 30, SWZ_IDENTITY, false);
        // r0 = (u - u0, v - v0, u1 - u, v1 - v); replicate swizzles keep this legal in ps_2_0
        put(OP_ADD | (3u << 24)); put(Dst(RT_TEMP, 0, 1)); put(Src(T, N, Replicate(in.swzU), false)); put(C);
        put(OP_ADD | (3u << 24)); put(Dst(RT_TEMP, 0, 2)); put(Src(T, N, Replicate(in.swzV), false)); put(C);
        put(OP_ADD | (3u << 24)); put(Dst(RT_TEMP, 0, 4)); put(Src(T, N, Replicate(in.swzU), true)); put(C);
        put(OP_ADD | (3u << 24)); put(Dst(RT_TEMP, 0, 8)); put(Src(T, N, Replicate(in.swzV), true)); put(C);
        // texkill only tests xyz in ps_2_0, so test w through r1 as well
        put(OP_MOV | (2u << 24)); put(Dst(RT_TEMP, 1, 0xF)); put(Src(RT_TEMP, 0, Replicate(3), false));
        put(OP_TEXKILL | (1u << 24)); put(Dst(RT_TEMP, 0, 0xF));
        put(OP_TEXKILL | (1u << 24)); put(Dst(RT_TEMP, 1, 0xF));
    }
    // mov oC0, c31
    put(OP_MOV | (2u << 24)); put(Dst(RT_COLOROUT, 0, 0xF)); put(Src(RT_CONST, 31, SWZ_IDENTITY, false));
    put(0x0000FFFFu);
    return k;
}

} // namespace psgen
