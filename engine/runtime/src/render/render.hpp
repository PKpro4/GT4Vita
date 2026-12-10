#pragma once

// The native renderer (PS2_RENDERER=native, default OFF). See docs/RENDERER_REWRITE.md.
//
// What it changes, in the PaRappa 2 spirit (docs/PARAPPA2_LESSONS.md): the GS is not imitated register by
// register and vertex by vertex on the one render thread. Work moves to where it is cheap:
//
//  1. VU thread, geometry: a VU1 chunk packet (one GIF tag, PACKED ST/RGBAQ/XYZ2) becomes ONE batch message with
//     ready Vertex structs (no per-qword GIF walk on the render thread).
//  2. VU thread, state: identical GS state writes are dropped before they reach the render thread (the "lazy
//     leader" of PaRappa 2): a state packet is reduced to the registers that really changed, and sent at all only
//     if one did. Every side-effecting register (TEX0/TEX2 with a CLUT load, TEXFLUSH, transfers, ...) forces the
//     whole packet through and forgets the shadow, so the picture stays the same.
//  3. Counters of the GS features the game really uses (what a native renderer must implement; the rest keeps
//     the old emulation as fallback).
//
// The hw renderer (gs/hw/hw.cpp) stays the oracle and the fallback: whatever this module does not take goes down
// the old GIF path unchanged, and a batch the render thread cannot draw natively is turned back into the exact GIF
// packet it came from.

#include "../gs/gs.hpp"

#include <cstdint>
#include <vector>

namespace ps2::render {

// True when PS2_RENDERER=native (read once; logs one line).
bool native();

// VU thread, from gif::out. True: the packet was consumed (drawn as a batch, reduced or dropped); false: the
// caller posts it as it is. Only valid on the VU thread (queue::Role::Vu).
bool vu_packet(int path, const std::uint8_t *data, std::uint32_t qwc);

// VU thread: a queue message other than a plain packet passes (resets, state loads, ...): forget the state shadow.
void note_other(std::uint32_t queue_type);

// Render thread: a queue::kNativeBatch message.
void apply_batch(const std::uint8_t *payload, std::uint32_t bytes);

// PS2_RENDER_SHADOW (model.cpp): CPU model of the 27A8 draw stage compared with the real output. `mem` = VU1 memory BEFORE the program ran,
// `kicks` = the buffers it kicked, `vf` = VF0..VF31 (32 x 16 bytes) as they were at the program start: the matrix block M0..M3 = vf28..31, viewport scale S = vf25,
// offset O = vf26, clamp C = vf24 live there (the stub only reloads them from TOP+0xC1.. when its operand says so; in the real race capture memory holds the right
// ones for about half of the calls). Called on the VU thread.
bool shadow_on();
void model_shadow(const std::uint8_t *mem, std::uint32_t top, const std::vector<std::vector<std::uint8_t>> &kicks, const std::uint8_t *vf);
void model_report();

// ---- chunk tags with ADC vertices (pure helpers; capreplay's `nativecheck` runs them against the GS vertex kick logic) ----
// A draw run of a planned batch: `count` vertices from `first` of the planned vertex array, drawn as a triangle strip (type 4) or a
// triangle list (type 3).
struct Run {
    std::uint32_t first, count, type;
};
// Decodes one chunk shaped geometry tag (GIF tag at data[0], qwc = 1 + 3 * nloop: PACKED, NREG 3, REGS ST/RGBAQ/XYZ(F)2, PRE set) into
// `v[nloop]` (max 700) and `adc[nloop]` (1: the XYZF2/XYZ2 write had ADC set, so the GS queues the vertex and draws nothing for that kick).
// Returns 0 when it is a tag the native path takes, else a reason number for why_name(). `prim` is the PRIM value of the tag.
int decode_tag(const std::uint8_t *data, std::uint32_t qwc, gs::Vertex *v, std::uint8_t *adc, std::uint32_t *nloop, std::uint64_t *prim, bool *xyzf);
const char *why_name(int why);
// The GS kick rules for the primitive `type` (3 list, 4 strip, 5 fan) turned into draw runs: a triangle is drawn when its last vertex has no
// ADC. `out_v` needs room for 3 * n vertices, `runs` for n. Returns the number of runs (0: nothing would be drawn); *out_nv = vertices in out_v.
std::uint32_t plan_runs(std::uint32_t type, const gs::Vertex *v, const std::uint8_t *adc, std::uint32_t n, gs::Vertex *out_v, Run *runs, std::uint32_t *out_nv);

// One `[render]` line with the counters since the last call (called from the 30 s VU report).
void report();

// Pure helpers, exposed so native/tools/render_check can test them on the PC without any game:
struct BatchHeader {
    std::uint32_t nloop, type;  // vertices, GS primitive type (3 triangles, 4 strip)
    std::uint32_t xyzf, pad;    // 1: the chunk kicks XYZF2 (REGS 0x412, the real GT4 shape), 0: XYZ2 (0x512). pad = number of Runs after the vertices (0: one strip/list of nloop)
    std::uint64_t prim;         // the PRIM register value of the tag
};
// A canonical GIF packet (1 + 3 * nloop qwords) rebuilt from a batch's vertices: what the old path would walk.
// `out` needs 16 * (1 + 3 * nloop) bytes.
struct VertexView {
    std::uint32_t x, y, z, f;  // z is the 24 bit depth for XYZF2 batches, f the fog byte
    std::uint32_t rgba[4];
    float s, t, q;
};
void rebuild_packet(const BatchHeader &h, const VertexView *v, std::uint8_t *out);

}
