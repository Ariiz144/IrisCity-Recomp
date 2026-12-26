// gtav - every XDK D3D hook used by the native renderer (shadow mode: observe, then call
// through). Addresses and argument layouts: d3d_map.h / docs/d3d_map.md.

#include "capture.h"
#include "d3d_map.h"
#include "renderer.h"
#include "resource_table.h"
#include "stats.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/kernel.h>
#include <rex/system.h>

#include <chrono>
#include <cstring>

namespace gtav::native {
void ProbeFrame();
}

using namespace gtav::native;

REXCVAR_DECLARE(std::string, gtav_native);

#define GTAV_COUNT_HOOK(addr, counter) \
  REX_EXTERN(__imp__sub_##addr);       \
  REX_HOOK_RAW(sub_##addr) {           \
    StatCount(counter);                \
    __imp__sub_##addr(ctx, base);      \
  }

GTAV_COUNT_HOOK(83818300, kStatRs)

// D3DQuery_Issue(query, flags) (the D3D function itself; GTA reaches it through two tail-calling
// wrappers).
REX_EXTERN(__imp__sub_83815FB0);
REX_HOOK_RAW(sub_83815FB0) {
  OnQueryIssue(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_83815FB0(ctx, base);
}

// GTA's query poll 832BA500(query, &samples) -> ready (calls D3DQuery_GetData without flush). With
// --gtav_native=on the command processor's count is a fake; the native renderer's count replaces
// it, and the query stays "not ready" until the native frame that drew it completed.
REX_EXTERN(__imp__sub_832BA500);
REX_HOOK_RAW(sub_832BA500) {
  uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
  __imp__sub_832BA500(ctx, base);
  static const bool on = REXCVAR_GET(gtav_native) == "on";
  if (!on || !out) return;
  uint32_t samples = 0;
  switch (OverrideQueryResult(query, &samples)) {
    case QueryOverride::kOriginal: return;
    case QueryOverride::kReady: ctx.r3.u64 = 1; break;
    case QueryOverride::kNotReady: ctx.r3.u64 = 0; break;
  }
  uint32_t be = __builtin_bswap32(samples);
  std::memcpy(base + out, &be, 4);
}

// DrawIndexedVertices(dev, ...) / DrawVertices(dev, ...)
REX_EXTERN(__imp__sub_83811030);
REX_HOOK_RAW(sub_83811030) {
  StatCount(kStatDrawIndexed);
  OnDrawIndexed(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
  uint32_t device = ctx.r3.u32;
  ProbeDrawBefore(device);
  __imp__sub_83811030(ctx, base);
  ProbeDrawAfter(device);
}

REX_EXTERN(__imp__sub_83810C18);
REX_HOOK_RAW(sub_83810C18) {
  StatCount(kStatDraw);
  OnDraw(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  __imp__sub_83810C18(ctx, base);
}

// 838087C8(dev, ...): runs recorded D3D command buffers (writes PM4 INDIRECT_BUFFER packets, the
// only game-called D3D function that does). The draws inside them were captured while recording.
REX_EXTERN(__imp__sub_838087C8);
REX_HOOK_RAW(sub_838087C8) {
  uint32_t device = ctx.r3.u32;
  auto write = [&] { return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + device + d3d::kDevCmdWrite)); };
  uint32_t before = device ? write() : 0;
  __imp__sub_838087C8(ctx, base);
  if (device) OnCommandBufferRun(device, before, write());
}
// SetPixelShader(dev, shader) / SetVertexShader(dev, shader) / SetIndices(dev, ib).
// (Skate 3's labels for the first two were swapped; the bound containers' type flags decide.)
REX_EXTERN(__imp__sub_83812190);
REX_HOOK_RAW(sub_83812190) {
  StatCount(kStatPs);
  OnSetPixelShader(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_83812190(ctx, base);
}

REX_EXTERN(__imp__sub_83812398);
REX_HOOK_RAW(sub_83812398) {
  StatCount(kStatVs);
  OnSetVertexShader(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_83812398(ctx, base);
}

REX_EXTERN(__imp__sub_83806E70);
REX_HOOK_RAW(sub_83806E70) {
  StatCount(kStatIndices);
  OnSetIndices(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_83806E70(ctx, base);
}

// BeginVertices(dev, primitive, vertex count, stride) -> r3 = vertex write pointer;
// EndVertices(dev) after the CPU wrote them.
REX_EXTERN(__imp__sub_83810218);
REX_HOOK_RAW(sub_83810218) {
  StatCount(kStatBeginVerts);
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
  __imp__sub_83810218(ctx, base);
  OnBeginVertices(device, primitive, count, stride, ctx.r3.u32);
}

// BeginIndexedVertices(dev, primitive, base vertex, vertex count, index count, index format, stride,
// &indices (r10), &vertices (stack)): the pointers land at dev+13848/13852.
REX_EXTERN(__imp__sub_838106D8);
REX_HOOK_RAW(sub_838106D8) {
  StatCount(kStatDrawOther);
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, vertices = ctx.r6.u32, indices = ctx.r7.u32,
           format = ctx.r8.u32, stride = ctx.r9.u32;
  int32_t base_vertex = ctx.r5.s32;
  __imp__sub_838106D8(ctx, base);
  OnBeginIndexedVertices(device, primitive, base_vertex, vertices, indices, format, stride);
}

REX_EXTERN(__imp__sub_83810208);
REX_HOOK_RAW(sub_83810208) {
  OnEndVertices();
  __imp__sub_83810208(ctx, base);
}

// Inline ALU constant load (dev, bank 0 VS / 1 PS, start, count) -> r3 = data pointer.
REX_EXTERN(__imp__sub_83813580);
REX_HOOK_RAW(sub_83813580) {
  uint32_t bank = ctx.r4.u32, start = ctx.r5.u32, count = ctx.r6.u32;
  __imp__sub_83813580(ctx, base);
  OnInlineConstants(bank, start, count, ctx.r3.u32);
}


// SetPending_AluConstants(dev, dirty mask (64-bit, MSB = registers 0-3), base 0x4000/0x4400, shadow):
// flushes shadow registers to the GPU, replacing inline-loaded values for those registers.
REX_EXTERN(__imp__sub_83818698);
REX_HOOK_RAW(sub_83818698) {
  StatCount(kStatAlu);
  OnFlushConstants(ctx.r5.u32 == 0x4400 ? 1 : 0, ctx.r4.u64);
  __imp__sub_83818698(ctx, base);
}

// SetVertexShaderConstantF / SetPixelShaderConstantF (dev, start, data, count): shadow writes.
REX_EXTERN(__imp__sub_83811EF0);
REX_HOOK_RAW(sub_83811EF0) {
  OnSetConstants(0, ctx.r4.u32, ctx.r6.u32);
  __imp__sub_83811EF0(ctx, base);
}

REX_EXTERN(__imp__sub_83811FC8);
REX_HOOK_RAW(sub_83811FC8) {
  OnSetConstants(1, ctx.r4.u32, ctx.r6.u32);
  __imp__sub_83811FC8(ctx, base);
}

// SetStreamSource(dev, stream, vb, offset, stride)
REX_EXTERN(__imp__sub_83806D50);
REX_HOOK_RAW(sub_83806D50) {
  StatCount(kStatStreams);
  OnSetStreamSource(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
  __imp__sub_83806D50(ctx, base);
}

// D3DDevice_Clear(dev, count, rects, flags, color, z (f1), stencil)
REX_EXTERN(__imp__sub_8380BCD8);
REX_HOOK_RAW(sub_8380BCD8) {
  // The register shadow is read after the call: Clear first applies pending render-target state
  // (surface pitch/bases). Read before, a clear of the 640-pitch shadow cascades at EDRAM 000 hit
  // the 1280-pitch scene depth there, and the far-plane fog meshes then covered the whole screen.
  uint32_t device = ctx.r3.u32, count = ctx.r4.u32, rects = ctx.r5.u32, flags = ctx.r6.u32, color = ctx.r7.u32,
           stencil = ctx.r9.u32;
  float z = float(ctx.f1.f64);  // Z takes r8's slot
  OnClearBegin(device);
  __imp__sub_8380BCD8(ctx, base);
  OnClear(device, flags, color, z, stencil, rects ? count : 0, rects);
}

// D3DDevice_Resolve(dev, flags, src rect, dest texture, dest point, level, slice, clear color (r10),
// clear Z (f1), clear stencil, parameters)
REX_EXTERN(__imp__sub_838045E0);
REX_HOOK_RAW(sub_838045E0) {
  OnResolve(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r10.u32, float(ctx.f1.f64), ctx.r8.u32,
            ctx.r9.u32);
  __imp__sub_838045E0(ctx, base);
}

// D3DDevice_Swap(dev, ...)
REX_EXTERN(__imp__sub_838146B8);
REX_HOOK_RAW(sub_838146B8) {
  ProbeFrame();
  OnCaptureSwap(ctx.r4.u32);
  if (!StatsEnabled()) {
    __imp__sub_838146B8(ctx, base);
    return;
  }
  uint32_t device = ctx.r3.u32;
  auto begin = std::chrono::steady_clock::now();
  __imp__sub_838146B8(ctx, base);
  StatsSwap(begin, std::chrono::steady_clock::now(), device);
}

// --- Phase A2: Explicit RAGE streaming + XDK D3D9 resource lifecycle hooks ---

static inline uint32_t ReadBe32(const uint8_t* base, uint32_t addr) {
  uint32_t v = 0;
  std::memcpy(&v, base + addr, 4);
  return __builtin_bswap32(v);
}

static inline uint32_t ToPhys(uint32_t va) {
  if (!va) return 0;
  uint32_t pa = REX_KERNEL_MEMORY()->GetPhysicalAddress(va);
  return pa != UINT32_MAX ? pa : (va & 0x1FFFFFFFu);
}

// grcVertexBufferXenon ctor (this+28 -> D3DVertexBuffer*, vb+24 & ~3 -> backing)
REX_EXTERN(__imp__sub_832C7F40);
REX_HOOK_RAW(sub_832C7F40) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_832C7F40(ctx, base);
  const uint32_t vb = self ? ReadBe32(base, self + 28) : 0;
  if (vb) OnRegisterResource(ResourceKind::kVertexBuffer, vb, ToPhys(ReadBe32(base, vb + 24) & ~3u), false);
}

// grcVertexBufferXenon(datResource&) (.rpf streaming Place)
REX_EXTERN(__imp__sub_832C7EA8);
REX_HOOK_RAW(sub_832C7EA8) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_832C7EA8(ctx, base);
  const uint32_t vb = self ? ReadBe32(base, self + 28) : 0;
  if (vb) OnRegisterResource(ResourceKind::kVertexBuffer, vb, ToPhys(ReadBe32(base, vb + 24) & ~3u), true);
}

// ~grcVertexBufferXenon()
REX_EXTERN(__imp__sub_832C0928);
REX_HOOK_RAW(sub_832C0928) {
  const uint32_t self = ctx.r3.u32;
  const uint32_t vb = self ? ReadBe32(base, self + 28) : 0;
  if (vb) OnUnregisterResource(vb);
  __imp__sub_832C0928(ctx, base);
}

// grcIndexBufferXenon ctor (this+12 -> D3DIndexBuffer*, ib+24 -> backing)
REX_EXTERN(__imp__sub_832ECE98);
REX_HOOK_RAW(sub_832ECE98) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_832ECE98(ctx, base);
  const uint32_t ib = self ? ReadBe32(base, self + 12) : 0;
  if (ib) OnRegisterResource(ResourceKind::kIndexBuffer, ib, ToPhys(ReadBe32(base, ib + 24)), false);
}

// grcIndexBufferXenon(datResource&) (.rpf streaming Place)
REX_EXTERN(__imp__sub_832ECF60);
REX_HOOK_RAW(sub_832ECF60) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_832ECF60(ctx, base);
  const uint32_t ib = self ? ReadBe32(base, self + 12) : 0;
  if (ib) OnRegisterResource(ResourceKind::kIndexBuffer, ib, ToPhys(ReadBe32(base, ib + 24)), true);
}

// ~grcIndexBufferXenon(int)
REX_EXTERN(__imp__sub_832ED020);
REX_HOOK_RAW(sub_832ED020) {
  const uint32_t self = ctx.r3.u32;
  const uint32_t ib = self ? ReadBe32(base, self + 12) : 0;
  if (ib) OnUnregisterResource(ib);
  __imp__sub_832ED020(ctx, base);
}

// grcTextureXenon(datResource&) (.rpf streaming Place; this+52 -> D3DBaseTexture*, +32 & ~0xFFF -> base)
REX_EXTERN(__imp__sub_832EBBC8);
REX_HOOK_RAW(sub_832EBBC8) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_832EBBC8(ctx, base);
  const uint32_t tex = self ? ReadBe32(base, self + 52) : 0;
  if (tex) OnRegisterResource(ResourceKind::kTexture, tex, ToPhys(ReadBe32(base, tex + 32) & ~0xFFFu), true);
}

// ~grcTextureXenon(int)
REX_EXTERN(__imp__sub_832EB548);
REX_HOOK_RAW(sub_832EB548) {
  const uint32_t self = ctx.r3.u32;
  const uint32_t tex = self ? ReadBe32(base, self + 52) : 0;
  if (tex) OnUnregisterResource(tex);
  __imp__sub_832EB548(ctx, base);
}

// D3DDevice_CreateTexture(...) -> D3DBaseTexture*
REX_EXTERN(__imp__sub_8380A598);
REX_HOOK_RAW(sub_8380A598) {
  __imp__sub_8380A598(ctx, base);
  const uint32_t tex = ctx.r3.u32;
  if (tex) OnRegisterResource(ResourceKind::kTexture, tex, ToPhys(ReadBe32(base, tex + 32) & ~0xFFFu), false);
}

// D3DDevice_CreateSurface(...) -> D3DSurface*
REX_EXTERN(__imp__sub_8380A6B8);
REX_HOOK_RAW(sub_8380A6B8) {
  __imp__sub_8380A6B8(ctx, base);
  const uint32_t surf = ctx.r3.u32;
  if (surf) OnRegisterResource(ResourceKind::kSurface, surf, 0, false);
}

// D3DResource_Release(res) -> new refcount
REX_EXTERN(__imp__sub_8380FA70);
REX_HOOK_RAW(sub_8380FA70) {
  const uint32_t res = ctx.r3.u32;
  __imp__sub_8380FA70(ctx, base);
  if (res && ctx.r3.u32 == 0) OnReleaseResource(res, 0);
}

// pgRscBuilder::FreeMemory(datResourceMap&) - frees virtual/physical .rpf resource chunks in bulk.
// Layout verified from sub_8322E3D8 / sub_83234598:
//   +0 u8 virtual_count, +1 u8 physical_count, +8 DatResourceChunk[]: {src(+0), dst(+4), size(+8)}, stride 12.
REX_EXTERN(__imp__sub_83234598);
REX_HOOK_RAW(sub_83234598) {
  const uint32_t map = ctx.r3.u32;
  if (map) {
    const uint32_t v_count = base[map + 0];
    const uint32_t p_count = base[map + 1];
    if (v_count <= 128 && p_count <= 128 && v_count + p_count <= 128) {
      for (uint32_t i = 0; i < v_count; ++i) {
        const uint32_t off = map + 8 + i * 12;
        const uint32_t dst = ReadBe32(base, off + 4);
        const uint32_t sz = ReadBe32(base, off + 8);
        if (dst && sz) {
          const uint64_t end = uint64_t(dst) + sz;
          OnEvictResourceRange(dst, end > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(end), false);
        }
      }
      OnResourceMapFree(v_count, p_count);
    }
  }
  __imp__sub_83234598(ctx, base);
}

// D3DDevice_SetRenderTarget(dev, index, surface)
REX_EXTERN(__imp__sub_83807660);
REX_HOOK_RAW(sub_83807660) {
  OnSetRenderTarget(ctx.r4.u32, ctx.r5.u32);
  __imp__sub_83807660(ctx, base);
}

// D3DDevice_SetDepthStencilSurface(dev, surface)
REX_EXTERN(__imp__sub_838079F0);
REX_HOOK_RAW(sub_838079F0) {
  OnSetDepthStencilSurface(ctx.r4.u32);
  __imp__sub_838079F0(ctx, base);
}
