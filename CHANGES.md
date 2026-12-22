# IrisCity-Recomp Changes (Linux / Intel Tiger Lake Iris Xe)

Based on upstream `gtav-recomp` `v0.6.0-linux` (`f536bad`). This repository is stripped to Linux-only source, scripts, docs, and patches; local runtime, game files, build trees, benchmarks, and working plans live outside the repo.

Only changes with a verified impact on FPS, frame pacing, audio, stability, or rendering glitches are included here.

## Performance & Frame Pacing

- **Forward-only shader switch-loop flattening (`gtav/src/native/loop_flatten.h`, `shader_compiler.cpp`, `xenosrecomp-tgl.patch`)**
  - Converts XenosRecomp's `while (true) { switch (pc) { ... } break; }` state machines into straight-line `if (pc == K)` blocks (merging non-branching runs) for both offline `XenosRecomp` and runtime background shader compilation.
  - Eliminates giant `OpLoopMerge` + `OpSwitch` wrappers around `OpImageSampleImplicitLod` / `OpKill` (up to 92 cases in CSM shadow lighting `ps_311BC83470B3F7A2`), cutting Intel ANV compile times and avoiding Gen12 divergent loop/sampler hangs.
- **Hoisted 2D texture handles/dimensions in `XenosRecomp` (`xenosrecomp-tgl.patch`)**
  - Reuses hoisted `Texture2D`, `SamplerState`, `dims`, and `1.0 / dims` per fetch slot across repeated taps (e.g., 25x CSM shadow fetches on `s15`), reducing redundant `resinfo` and `OpFDiv` ops on Iris Xe.
- **Staggered reflection cube updates (`gtav/src/native/backend.cpp`)**
  - Changes `gtav_native_cube_every > 1` from skipping all 6 faces on odd frames and redrawing all 6 on even frames to staggering faces evenly across frames (`N=2`: 3/f, `N=3`: 2/f, `N=6`: 1/f), removing alternating-frame ~250–345 draw sawtooth spikes.
- **AVX2/SSSE3 byteswapping & direct texture decode (`gtav/src/native/byteswap_simd.h`, `gtav/src/native/textures.cpp`, `gtav/src/native/backend.cpp`)**
  - Adds 32 B/step AVX2 `SwapUnitAvx2` (16-bit & 32-bit units) and `Swap16In32Avx2` paths for index buffers and texture endian swaps.
  - Decodes `Convert::kNone` textures directly into the output buffer with a `thread_local` row buffer and `thread_local DecodedTexture`; skips the `std::all_of` zero scan after initial diagnostics.
  - Boot texture upload burst improved from `0.132 / 0.102 ms/tex` to `0.081 ms/tex`.
- **Shared-constant prefix reuse (`gtav/src/native/backend.cpp`)**
  - Only zeroes and compares the first 768 bytes of shared constants for non-indirect draws (keeping the full 1,792-byte block only for `vfetchIndirect` shaders).
- **Pipeline cache save throttling (`gtav/src/native/renderer.cpp`)**
  - Throttles `vkGetPipelineCacheData` + disk writes (69–83 MB) from every 20 s to `>=16` new pipelines and `>=120 s` (or `>=300 s` trickle), eliminating periodic save hitches during driving.
- **Batched texture descriptor eviction & deferred resource graveyard (`gtav/src/native/backend.cpp`)**
  - Replaces one-shot eviction spikes at 10% free descriptors with incremental `partial_sort` batches (starting at 25% free) and drains retired textures/buffers gradually across frames.
- **Optional native CPU tuning (`gtav/CMakeLists.txt`)**
  - Adds `GTAV_NATIVE_MARCH` (`-march=native -mtune=native`) for local Linux builds.
- **FSR 1 EASU/RCAS upscaling & anisotropic filtering (`gtav/src/native/shaders/native_blit.hlsl`, `backend.cpp`, `menu.cpp`)**
  - Adds optional `PSFsr` (`gtav_native_fsr` = 0/1/2) for pairing with `gtav_native_render_scale < 1.0` (e.g., `0.75x`), and `gtav_native_force_anisotropy` to boost mipmapped repeating color samplers up to `gtav_native_max_anisotropy`.
  - Updates `ApplyLowEndPreset()` defaults (`gtav_native_record_workers=1`, `gtav_native_fsr=1`, `gtav_native_render_scale=0.75`).

## Stability, Hang, Audio & Glitch Fixes

- **Linux fence-wait default (`gtav/src/native/capture.cpp`)**
  - Defaults `gtav_native_fence_wait=true` (`1000 ms` timeout) on Linux so the command processor waits for queued frames before GTA V recycles streamed meshes and textures (fixing one-frame exploded geometry, stretched ribbons, black ground/sky slabs, and dark-world frames).
- **Vulkan fence submission sync & stale swapchain rebuild (`gtav/src/native/renderer.cpp`)**
  - Synchronizes `Retire()` / readback waits with `gtav-submit` via `WaitFenceSubmitted` / `MarkFenceSubmitted` so `vkWaitForFences` never races `vkQueueSubmit`.
  - Rebuilds the swapchain when `acquire` or `present` reports out-of-date even if the window size did not change.
- **MSAA resolve & depth-pack correctness (`gtav/src/native/backend.cpp`, `gtav/src/native/shaders/native_blit.hlsl`)**
  - Adds `PSDepthMsaa` and `PSDepthPackMsaa` shaders for multisampled depth copies/packs.
  - Routes multisampled color resolves through `PSResolve` (via `MsaaScratch`) when format conversion, 7e3 encoding, fixed16 scaling, or HDR float NaN/Inf sanitization is required; clamps scaled resolve/copy rectangles to valid texture bounds.
  - Matches `PromotedMsaa` in `Clear()` alias/G-buffer alpha-1 sweeps and scales `MsaaScratch` and `HoldFront` dimensions properly.
- **Linear & 1x1 writeback bounds + restamping (`gtav/src/native/backend.cpp`, `gtav/src/native/shaders/native_memory.hlsl`)**
  - Adds `32_32_FLOAT` (`mode = 5`) support to `CSResolveToMemory` and `GuestLayoutOf` for ocean heightfield offset writebacks.
  - Copies only valid `(width, height)` rows for linear writebacks and only texel `(0,0)` for 1x1 tiled writebacks, preventing stale readback buffer bytes from clobbering adjacent guest memory.
  - Adds `gtav_native_restamp_writebacks` to keep `resolve_stamps` hashes in sync after GPU-to-guest writebacks.
- **Conservative pass-boundary draw state reset (`gtav/src/native/backend.cpp`)**
  - Resets `kDsScissor | kDsBias` alongside `kDsPipeline | kDsViewports` whenever `bound_fb` changes.
- **Precompile cached shaders & hold-wait default (`gtav/src/native/shader_compiler.{cpp,h}`, `backend.cpp`)**
  - Adds `PrecompileCachedShaders()` hook and lowers `gtav_native_hold_wait_ms` default from `150 ms` to `8 ms` to avoid long pipeline-wait stalls.
- **Exact game clock pacing & step telemetry (`gtav/src/frame_limit.cpp`)**
  - Tracks clamped `>=66 ms` frames and max step alongside exact remainder accounting (paired with `__uint128_t` remainder in `rexglue-sdk/src/core/clock.cpp` and `xma_fresh_contexts=64` / `audio_maxqframes=20` / click-free underrun fade in `rexglue-sdk`, deployed locally).
- **Minimap radar zoom fix (`gtav/src/radar_zoom_fix.cpp`)**
  - Restores expected radar zoom behavior during gameplay.
- **Ctrl+Super release-chord guard (`gtav/src/native/renderer.cpp`)**
  - Defers lone `Ctrl` press briefly so releasing mouse capture with `Ctrl+Super` does not toggle stealth.

## Repository Cleanup

- Removed Windows, macOS, Android, and iOS build scripts, tool directories, patches, and platform-specific documentation.
- Moved local `runtime/`, `game-files/`, `xenosrecomp/`, `benchmarks/`, `config/`, `build-tgl/`, `build/`, local launch/build/benchmark scripts, and working plans to a sibling development folder (`IrisCity-Recomp-dev`).
