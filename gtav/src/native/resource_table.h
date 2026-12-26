// gtav - Phase A2 (SavageWind/NVN-style explicit lifecycle): RAGE + XDK resource handle table.
//
// Hooks BOTH dynamic XDK allocation AND in-place .rpf streaming placement/destruction in TU27:
//   grcVertexBufferXenon ctor / Place / ~dtor:  0x832C7F40 / 0x832C7EA8 / 0x832C0928
//   grcIndexBufferXenon  ctor / Place / ~dtor:  0x832ECE98 / 0x832ECF60 / 0x832ED020
//   grcTextureXenon      Place / ~dtor:         0x832EBBC8 / 0x832EB548
//   D3DDevice_CreateTexture / CreateSurface:    0x8380A598 / 0x8380A6B8
//   D3DResource_Release:                        0x8380FA70
//   SetRenderTarget / SetDepthStencilSurface:   0x83807660 / 0x838079F0
//
// Indexes live resources by guest D3D object pointer AND guest physical backing address so
// DrawFront/RecordDraw can prove exact streaming + dynamic coverage before retiring write_watch.

#pragma once

#include <cstdint>

namespace gtav::native {

enum class ResourceKind : uint8_t {
  kUnknown = 0,
  kVertexBuffer = 1,
  kIndexBuffer = 2,
  kTexture = 3,
  kSurface = 4,
};

struct ResourceHandle {
  uint32_t guest_obj = 0;     // guest virtual D3D resource header pointer
  uint32_t backing_phys = 0;  // guest physical backing address (0 if unknown / EDRAM surface)
  uint32_t generation = 0;    // monotonic handle generation
  ResourceKind kind = ResourceKind::kUnknown;
  bool streamed = false;      // true if registered via datResource Place (.rpf)
};

void OnRegisterResource(ResourceKind kind, uint32_t guest_obj, uint32_t backing_phys, bool streamed);
void OnUnregisterResource(uint32_t guest_obj);
void OnReleaseResource(uint32_t guest_obj, uint32_t new_refcount);
void OnEvictResourceRange(uint32_t start, uint32_t end, bool is_physical);
void OnResourceMapFree(uint32_t virt_chunks, uint32_t phys_chunks);
void OnSetRenderTarget(uint32_t index, uint32_t surface);
void OnSetDepthStencilSurface(uint32_t surface);

// Coverage telemetry: checks backing physical addresses for VB/IB/Tex + object pointers for RT/DS.
void NoteDrawCoverageA2(uint32_t vb_phys, uint32_t ib_phys, const uint32_t rt_objs[4], uint32_t ds_obj);
void OnResourceTableSwap(uint64_t frame);

}  // namespace gtav::native
