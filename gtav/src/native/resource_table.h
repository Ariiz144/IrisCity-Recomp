// gtav - Phase A (SavageWind/NVN-style explicit lifecycle): guest D3D9 resource handle table.
//
// Tracks every D3D resource created/destroyed through the verified TU27 XDK entry points:
//   CreateVertexBuffer     0x8380EDF0
//   CreateIndexBuffer      0x8380EEC8
//   CreateTexture          0x8380A598
//   CreateSurface          0x8380A6B8
//   D3DResource_Release    0x8380FA70
//   SetRenderTarget        0x83807660
//   SetDepthStencilSurface 0x838079F0
//
// Phase A starts by recording explicit handles + active RT/DS bindings and measuring exact
// coverage of drawn VBs/IBs/Textures/RTs/DSs vs in-place .rpf streaming descriptors.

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
  uint32_t guest_obj = 0;      // guest virtual D3D resource header pointer
  uint32_t backing_phys = 0;   // guest physical backing address (if known)
  uint32_t size = 0;           // byte size for VB/IB (0 for textures/surfaces initially)
  uint32_t generation = 0;     // monotonic handle generation (detects address reuse)
  ResourceKind kind = ResourceKind::kUnknown;
  bool alive = false;
};

// Called from d3d_hooks.cpp on verified TU27 lifecycle transitions.
void OnCreateResource(ResourceKind kind, uint32_t guest_obj, uint32_t backing_phys, uint32_t size);
void OnReleaseResource(uint32_t guest_obj, uint32_t new_refcount);
void OnSetRenderTarget(uint32_t index, uint32_t surface);
void OnSetDepthStencilSurface(uint32_t surface);

// Fast lookup / coverage telemetry (called from capture / backend).
bool LookupResource(uint32_t guest_obj, ResourceHandle* out = nullptr);
void NoteDrawResourceCoverage(uint32_t vb_obj, uint32_t ib_obj, const uint32_t rt_objs[4], uint32_t ds_obj);
void OnResourceTableSwap(uint64_t frame);

}  // namespace gtav::native
