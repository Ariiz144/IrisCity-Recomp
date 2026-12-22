// gtav - radar zoom easing at frame rates above the 360's 30 fps.
//
// sub_8228A888 updates the minimap's Scaleform transform each frame. Its zoom (and offset) ease
// toward their targets one step at a time, but only when more than 25 ms of game time
// (0x83DDDBE8) have passed since 0x839FF0D4, and the function stores the game time there on every
// call. At 30 fps a frame is ~33 ms, so the 360 eased every frame. Above 40 fps a frame is under
// 25 ms, the test never passes and the zoom stays where it was: after a cutscene or getting into a
// car the radar stays zoomed far in (the GPS line, drawn at a fixed width in map units, looks far
// too wide) until a frame hitch steps it or the pause menu snaps it.
//
// Once a frame (from the frame hook in frame_limit.cpp) the timestamp is set back to the time of
// the last update that stepped, so the zoom eases once every 25 ms of game time, as on the 360.
// Whether this runs before or after the radar update in a frame does not matter: the value the
// update left there says when it ran and, compared with what was put back, whether it stepped.

#include <cstdint>

namespace {

constexpr uint32_t kLastRadarUpdate = 0x839FF0D4;  // u32, game time (ms) at the last radar update
constexpr uint32_t kStepMs = 25;                    // the game's own threshold (> 0x19)

uint32_t be32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void store_be32(uint8_t* base, uint32_t addr, uint32_t v) {
  uint8_t* p = base + addr;
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}

bool g_started = false;
uint32_t g_last_step = 0;  // game time of the last radar update that stepped

}  // namespace

namespace gtav {

// Called once per frame on the main thread.
void RadarZoomFrame(uint8_t* base) {
  const uint32_t seen = be32(base, kLastRadarUpdate);  // what the last radar update stored
  if (!g_started || seen < g_last_step) {  // first frame, or the game time went back (a new session)
    g_started = true;
    g_last_step = seen;
  } else if (seen - g_last_step > kStepMs) {
    g_last_step = seen;  // that update stepped
  }
  store_be32(base, kLastRadarUpdate, g_last_step);
}

}  // namespace gtav
