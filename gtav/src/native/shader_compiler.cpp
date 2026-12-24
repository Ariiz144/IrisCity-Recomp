// gtav - background compiler for shaders the precompiled set lacks.
//
// The SPIR-V shipped next to the exe covers the shaders seen while the census was taken; the game
// streams in more as the world loads (hundreds outdoors). A shader created without SPIR-V is
// written to <exe>/shader_cache/<name>.bin and compiled here exactly like the offline census
// (tools/native/shader_census.py): XenosRecomp -> HLSL -> DXC -> SPIR-V into the SPIR-V dir.
// The backend retries missing shaders whenever CompileGeneration() moves, so a draw that was
// skipped renders a few hundred milliseconds later and the result persists for later runs.

#include "shader_compiler.h"
#include "../linux_threads.h"

#include "constant_array_fix.h"
#include "loop_flatten.h"
#include "spirv_stamp.h"
#include "paths.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif
#if defined(__linux__) || defined(__ANDROID__)
#include <cerrno>
#include <fcntl.h>
#include <sched.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif
#ifdef __ANDROID__
// The phone translates its shaders itself, like the desktop: XenosRecomp and dxc come in the APK's
// native library folder (the only place an app may execute files from), plus the Adreno fixes the
// PC's Build for Android used to apply (uniform-buffer constants, no 64-bit integers).
#include <dlfcn.h>
#include "adreno_shader_fix.h"
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// iOS cannot start processes: every shader comes precompiled from the Mac (spirv dir).
#if defined(__APPLE__) && TARGET_OS_IPHONE
#define GTAV_NATIVE_COMPILE_DEFAULT false
#else
#define GTAV_NATIVE_COMPILE_DEFAULT true
#endif
REXCVAR_DEFINE_BOOL(gtav_native_compile, GTAV_NATIVE_COMPILE_DEFAULT, "GTAV",
                    "Compile shaders that have no precompiled SPIR-V in the background (tools/ next to the exe)");
// iOS: shaders without SPIR-V are still written to shader_cache/<name>.bin, for the Mac to translate
// (tools/ios: the iPhone step pulls them and pushes the SPIR-V back).
REXCVAR_DEFINE_BOOL(gtav_native_save_missing_shaders, !GTAV_NATIVE_COMPILE_DEFAULT, "GTAV",
                    "Without --gtav_native_compile: still save shaders that have no SPIR-V to shader_cache/");
REXCVAR_DECLARE(std::string, gtav_native_spirv_dir);

namespace gtav::native {
namespace fs = std::filesystem;

namespace {

std::atomic<uint64_t> g_generation{0};
std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<std::string> g_queue;  // shader names ("ps_<HASH>")
std::unordered_set<std::string> g_seen;
std::unordered_set<std::string> g_present;  // .spv on disk: found at intake or compiled since
std::unordered_set<std::string> g_failed_names;
std::condition_variable g_done_cv;  // a compile finished (WaitForShader)
std::atomic<uint32_t> g_pending{0};  // in intake, queued or compiling
std::atomic<uint32_t> g_ok{0}, g_failed{0};
bool g_started = false;
// New shaders arrive on game threads (the D3D create hooks). The disk checks and the container
// write happen on an intake thread: on the busy USB disk each exists() / fopen took ~50 ms, on
// the game thread, while streaming in a new area created dozens of shaders.
struct Intake {
  std::string name;
  std::vector<uint8_t> container;
};
std::deque<Intake> g_intake;
std::condition_variable g_intake_cv;
bool g_intake_started = false;

#ifdef __ANDROID__
// The folder this library was loaded from (the APK's native library folder).
fs::path ToolsDir() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&CompileGeneration), &info) && info.dli_fname)
    return fs::path(info.dli_fname).parent_path();
  return {};
}
fs::path XenosRecompPath() { return ToolsDir() / "libxenosrecomp_exe.so"; }
fs::path DxcPath() { return ToolsDir() / "libdxc_exe.so"; }
// Written by the setup screen from the APK's kit (XenosRecomp's header with the Adreno edits).
fs::path ShaderCommonPath() { return ExeDir() / "tools" / "shader_common.h"; }
#else
fs::path ToolsDir() { return ExeDir() / "tools"; }
#ifdef _WIN32
fs::path XenosRecompPath() { return ToolsDir() / "XenosRecomp.exe"; }
fs::path DxcPath() { return ToolsDir() / "dxc.exe"; }
#else
fs::path XenosRecompPath() { return ToolsDir() / "XenosRecomp"; }
fs::path DxcPath() { return ToolsDir() / "dxc"; }
#endif
fs::path ShaderCommonPath() { return ToolsDir() / "shader_common.h"; }
#endif
fs::path SpirvDirPath() {
  const std::string& dir = REXCVAR_GET(gtav_native_spirv_dir);
  return dir.empty() ? fs::path(DefaultSpirvDir()) : fs::path(dir);
}
// Next to the SPIR-V dir: build/shader_cache in a dev tree, data/shader_cache in a release install.
#if defined(__APPLE__) && TARGET_OS_IPHONE
fs::path CacheDir() { return ExeDir() / "shader_cache"; }  // Documents: the bundle is read-only
#else
fs::path CacheDir() { return SpirvDirPath().parent_path() / "shader_cache"; }
#endif

// Runs a command line without a console window; true on exit code 0.
bool Run(const std::vector<std::string>& args) {
#ifdef _WIN32
  std::wstring cmd;
  for (const auto& a : args) {
    if (!cmd.empty()) cmd += L' ';
    cmd += L'"' + fs::path(a).wstring() + L'"';
  }
  STARTUPINFOW si{sizeof(si)};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                      nullptr, nullptr, &si, &pi))
    return false;
  if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_TIMEOUT) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return code == 0;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  (void)args;
  return false;
#elif defined(__ANDROID__) || defined(__linux__)
  if (args.empty()) return false;
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  if (posix_spawn_file_actions_init(&fa) != 0) return false;
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
#ifdef __ANDROID__
  // The tools' shared libraries (libdxcompiler.so) are next to them, in the APK's library folder.
  std::vector<std::string> env_s;
  for (char** e = environ; *e; ++e)
    if (std::strncmp(*e, "LD_LIBRARY_PATH=", 16) != 0) env_s.push_back(*e);
  env_s.push_back("LD_LIBRARY_PATH=" + ToolsDir().string());
  std::vector<char*> envp;
  for (std::string& e : env_s) envp.push_back(e.data());
  envp.push_back(nullptr);
  char* const* child_env = envp.data();
#else
  char* const* child_env = environ;
#endif
  pid_t pid = -1;
  int err = posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), child_env);
  posix_spawn_file_actions_destroy(&fa);
  if (err != 0) return false;
  setpriority(PRIO_PROCESS, id_t(pid), 5);  // below the game's threads
#if !defined(__ANDROID__)
  if (const char* cpus = gtav::linux_threads::BackgroundCpuList(); cpus && *cpus) {
    cpu_set_t set;
    CPU_ZERO(&set);
    const char* p = cpus;
    bool any = false;
    while (*p) {
      char* end = nullptr;
      long a = std::strtol(p, &end, 10);
      if (end == p) break;
      long b = a;
      p = end;
      if (*p == '-') {
        b = std::strtol(p + 1, &end, 10);
        if (end != p + 1) p = end;
      }
      for (long c = std::max(0L, a); c <= std::min(long(CPU_SETSIZE - 1), b); ++c) {
        CPU_SET(int(c), &set);
        any = true;
      }
      if (*p == ',') ++p;
    }
    if (any) sched_setaffinity(pid, sizeof(set), &set);
  }
#endif
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
#else
  std::string cmd = "nice -n 5 ";
  for (const auto& a : args) {
    cmd += '\'';
    for (char c : a) {
      if (c == '\'') cmd += "'\\''";
      else cmd += c;
    }
    cmd += "' ";
  }
  cmd += ">/dev/null 2>&1";
  return std::system(cmd.c_str()) == 0;
#endif
}

// The sun passes' constant arrays (constant_array_fix.h) and forward-only switch loops
// (loop_flatten.h), fixed in the HLSL file before DXC.
bool PreprocessHlslInFile(const fs::path& hlsl, const std::string& name, std::string* out_text) {
  std::ifstream in(hlsl);
  if (!in) return false;
  std::stringstream ss;
  ss << in.rdbuf();
  std::string text = ss.str();
  const bool widened = gtav::native::WidenConstantArrays(text);
  const bool flattened = gtav::native::FlattenForwardSwitchLoop(text);
  if (widened || flattened) {
    std::ofstream out(hlsl, std::ios::trunc);
    if (!out || !(out << text)) return false;
    if (widened) REXLOG_INFO("[native] shader {}: constant array accessors widened", name);
    if (flattened) REXLOG_INFO("[native] shader {}: forward switch loop flattened", name);
  }
  if (out_text) *out_text = std::move(text);
  return true;
}

// HLSL -> <spirv>/<name>.spv with the same DXC arguments as the offline census.
bool CompileHlsl(const fs::path& hlsl, const std::string& name, bool pixel, const std::string* preloaded = nullptr) {
  std::string hlsl_text;
  const std::string* src_text = preloaded;
  if (!src_text) {
    if (!PreprocessHlslInFile(hlsl, name, &hlsl_text)) return false;
    src_text = &hlsl_text;
  }
  const fs::path spirv = SpirvDirPath();
  const fs::path tmp = spirv / (name + ".spv.tmp"), out = spirv / (name + ".spv");
  const fs::path dxc = DxcPath();
  std::vector<std::string> args = {dxc.string(), "-T", pixel ? "ps_6_0" : "vs_6_0", "-HV", "2021",
                                   "-all-resources-bound", "-spirv", "-fvk-use-dx-layout",
                                   "-Wno-ignored-attributes", "-Qstrip_debug"};
  if (!pixel) args.push_back("-fvk-invert-y");
  args.insert(args.end(), {"-Fo", tmp.string(), hlsl.string()});
  if (!Run(args)) return false;
#ifdef __ANDROID__
  {
    // No shaderInt64 on Adreno (Vulkan 1.1): 64-bit integers -> uvec2.
    std::error_code rm_ec;
    std::ifstream f(tmp, std::ios::binary | std::ios::ate);
    const std::streamoff fsz = f ? f.tellg() : -1;
    if (fsz <= 0 || (fsz % 4) != 0) {
      fs::remove(tmp, rm_ec);
      return false;
    }
    f.seekg(0);
    std::vector<uint32_t> words(size_t(fsz) / 4);
    if (!f.read(reinterpret_cast<char*>(words.data()), fsz)) {
      fs::remove(tmp, rm_ec);
      return false;
    }
    f.close();
    std::string err;
    if (words.empty() || !gtav::adreno::LowerInt64(words, &err)) {
      REXLOG_WARN("[native] shader {}: lower_int64: {}", name, err);
      fs::remove(tmp, rm_ec);
      return false;
    }
    std::ofstream of(tmp, std::ios::binary | std::ios::trunc);
    if (!of || !of.write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * 4))) {
      fs::remove(tmp, rm_ec);
      return false;
    }
  }
#endif
  // Vertex shaders with computed-index fetches need the raw streams (see Backend::Shader).
  if (!pixel && src_text->find("= vfetchIndirect(") != std::string::npos) {
    std::ofstream ind(spirv / (name + ".indirect"));
    if (!ind) return false;
  }
  std::error_code ec;
  fs::rename(tmp, out, ec);  // the marker exists before the backend can see the .spv
  return !ec;
}

// Variants of game shaders, made on the player's machine from their own shader: XenosRecomp's
// translation with one line replaced, compiled to <shader><suffix>.spv. Nothing translated from
// the game ships with the exe; only the rule does.
struct Variant {
  const char* shader;
  const char* suffix;
  const char* find;
  const char* replace;
  const char* find2 = nullptr;  // optional second line
  const char* replace2 = nullptr;
};
constexpr Variant kVariants[] = {
    // Tile classification (--gtav_native_tile_penumbra_all, Backend::TileOverride). The game adds
    // 64 (the penumbra flag) only when the 2x2 shadow-mask alphas differ; a 1/255 filtering
    // difference from the Xbox flips it and the 16x16 tile takes the cheap lit/shadowed variant
    // (blocky shadows and car reflections). The variant always sets the flag, so every non-sky
    // tile takes the full per-pixel path, which is right for uniform tiles too.
    // The per-pixel sun draw also skips tiles whose largest sun visibility (oC0.z) is 0.05 or less,
    // which the uniform draw covered: with every tile flagged, fully shadowed tiles got no sun pass
    // and kept the target's old contents (light 16x16 squares in shade, often on the phone, whose
    // point-sampled shadows give more exact zeros). The second line keeps non-sky tiles above it.
    // "_tiles2": made again over an older "_tiles" variant.
    {"ps_D258EBE32001470C", "_tiles2", "r0.y = select(r0.y > 0.0, c255.x, c255.y);", "r0.y = c255.x;",
     "oC0.z = select(r0.w > 0.0, r1.x, c255.z);", "oC0.z = select(r0.w > 0.0, max(r1.x, 0.0625), c255.z);"},
};

bool VariantsOnDisk(const std::string& name) {
  std::error_code ec;
  for (const Variant& v : kVariants) {
    if (name == v.shader && !fs::exists(SpirvDirPath() / (name + v.suffix + ".spv"), ec)) return false;
  }
  return true;
}

bool CompileVariants(const std::string& name, const std::string& base_text) {
  bool ok = true;
  for (const Variant& v : kVariants) {
    if (name != v.shader) continue;
    std::string text = base_text;
    size_t at = text.find(v.find);
    if (at == std::string::npos || text.find(v.find, at + 1) != std::string::npos) {
      REXLOG_WARN("[native] shader variant {}{}: the line to replace was not found exactly once", name, v.suffix);
      ok = false;
      continue;
    }
    text.replace(at, std::strlen(v.find), v.replace);
    if (v.find2) {
      size_t at2 = text.find(v.find2);
      if (at2 == std::string::npos || text.find(v.find2, at2 + 1) != std::string::npos) {
        REXLOG_WARN("[native] shader variant {}{}: the second line to replace was not found exactly once", name, v.suffix);
        ok = false;
        continue;
      }
      text.replace(at2, std::strlen(v.find2), v.replace2);
    }
    const fs::path out = CacheDir() / (name + v.suffix + ".hlsl");
    std::ofstream of(out, std::ios::trunc);
    if (!of || !(of << text)) {
      ok = false;
      continue;
    }
    of.close();
    ok = CompileHlsl(out, name + v.suffix, name.rfind("ps_", 0) == 0) && ok;
  }
  return ok;
}

bool Compile(const std::string& name) {
  const fs::path cache = CacheDir();
  const bool pixel = name.rfind("ps_", 0) == 0;
  const fs::path bin = cache / (name + ".bin"), hlsl = cache / (name + ".hlsl");
  std::error_code ec;
  if (!Run({XenosRecompPath().string(), bin.string(), hlsl.string(), ShaderCommonPath().string()}) ||
      !fs::exists(hlsl, ec))
    return false;
  std::string text;
  if (!PreprocessHlslInFile(hlsl, name, &text)) return false;
#ifdef __ANDROID__
  {
    // Every shader's constants from uniform buffers (the Adreno path, as the PC pack made them).
    std::string err;
    if (!gtav::adreno::UboConstants(text, &err)) {
      REXLOG_WARN("[native] shader {}: ubo constants: {}", name, err);
      return false;
    }
    std::ofstream of(hlsl, std::ios::binary | std::ios::trunc);
    if (!of || !(of << text)) return false;
  }
#endif
  // Variants first: the backend retries every missing shader once the base .spv appears.
  if (!CompileVariants(name, text)) return false;
  return CompileHlsl(hlsl, name, pixel, &text);
}

void Worker() {
  for (;;) {
    std::string name;
    {
      std::unique_lock lock(g_mutex);
      g_cv.wait(lock, [] { return !g_queue.empty(); });
      name = std::move(g_queue.front());
      g_queue.pop_front();
    }
    const bool ok = Compile(name);
    {
      std::lock_guard lock(g_mutex);
      (ok ? g_present : g_failed_names).insert(name);
      g_pending.fetch_sub(1, std::memory_order_relaxed);
    }
    g_done_cv.notify_all();
    if (ok) {
      g_generation.fetch_add(1, std::memory_order_release);
      uint32_t n = g_ok.fetch_add(1) + 1;
      if (n <= 5 || n % 50 == 0) REXLOG_INFO("[native] compiled {} new shaders (latest {})", n, name);
    } else {
      uint32_t n = g_failed.fetch_add(1) + 1;
      REXLOG_WARN("[native] shader {} failed to compile ({} failures); its draws stay skipped", name, n);
    }
  }
}

void Enqueue(const std::string& name) {
  std::lock_guard lock(g_mutex);
  if (!g_started) {
    g_started = true;
    // Low-priority workers: two were enough to catch up after a streaming burst with the
    // precompiled set; a first run with no SPIR-V compiles every shader the game creates, so
    // machines with more cores get more (a third of them).
    // A first launch compiles all ~3,600 while the game boots and draws wait for them: half the
    // threads (a Steam Deck's 2 workers at a third took minutes).
    int workers = std::max(2, int(std::thread::hardware_concurrency()) / 2);
    for (int i = 0; i < workers; i++) std::thread(Worker).detach();
  }
  g_queue.push_back(name);
  g_cv.notify_one();
}

}  // namespace

uint64_t CompileGeneration() { return g_generation.load(std::memory_order_acquire); }

uint32_t PendingShaders() { return g_pending.load(std::memory_order_relaxed); }

namespace {
std::unordered_set<std::string> g_missing_at_draw;  // g_mutex
}

void NoteMissingAtDraw(const std::string& name) {
  std::lock_guard lock(g_mutex);
  if (!g_present.count(name)) g_missing_at_draw.insert(name);
}

ShaderStats GetShaderStats() {
  ShaderStats s;
  std::lock_guard lock(g_mutex);
  s.created = uint32_t(g_seen.size());
  for (const auto& name : g_seen)
    if (g_present.count(name)) s.ready++;
  s.compiled_this_run = g_ok.load();
  s.pending = g_pending.load();
  std::error_code ec;
  s.can_compile = REXCVAR_GET(gtav_native_compile) && fs::exists(DxcPath(), ec);
  s.failed.assign(g_failed_names.begin(), g_failed_names.end());
  for (const auto& name : g_missing_at_draw)
    if (!g_present.count(name)) s.missing_at_draw.push_back(name);
  std::sort(s.failed.begin(), s.failed.end());
  std::sort(s.missing_at_draw.begin(), s.missing_at_draw.end());
  return s;
}

bool WaitForShader(const std::string& name, int timeout_ms) {
  std::unique_lock lock(g_mutex);
  if (g_present.count(name)) return true;
  if (!g_seen.count(name) || g_failed_names.count(name)) return false;
  // Queued behind others: compile it next.
  if (auto it = std::find(g_queue.begin(), g_queue.end(), name); it != g_queue.end() && it != g_queue.begin()) {
    g_queue.erase(it);
    g_queue.push_front(name);
  }
  const auto start = std::chrono::steady_clock::now();
  const bool done = g_done_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
    return g_present.count(name) || g_failed_names.count(name);
  });
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  static uint32_t logged = 0;
  if (ms > 50 && logged++ < 20) REXLOG_INFO("[native] waited {:.0f} ms for shader {} to compile", ms, name);
  return done && g_present.count(name);
}

bool ShaderOnDisk(const std::string& name) {
  std::lock_guard lock(g_mutex);
  return g_present.count(name) != 0;
}

// Once, before the first shader is translated or the backend reads the folder: the game creates
// (and this file translates) its first shaders before the renderer's backend starts, so a check
// in the backend alone deleted fresh SPIR-V that g_present already listed (draws then missing).
void PrepareSpirvDir() {
  static std::once_flag once;
  std::call_once(once, [] {
    // Only where shaders are translated here: a precompiled set (iPhone) comes with its own app.
    if (!REXCVAR_GET(gtav_native_compile)) return;
    if (RefreshSpirvDir(SpirvDirPath()))
      REXLOG_INFO("[native] shaders from an older translation removed: they are translated again on use ({})",
                  kSpirvStamp);
  });
}

static void IntakeWorker() {
  PrepareSpirvDir();
  std::error_code ec;
  const fs::path spirv_dir = SpirvDirPath();
  const fs::path cache_dir = CacheDir();
  fs::create_directories(spirv_dir, ec);
  fs::create_directories(cache_dir, ec);
  for (;;) {
    Intake item;
    {
      std::unique_lock lock(g_mutex);
      g_intake_cv.wait(lock, [] { return !g_intake.empty(); });
      item = std::move(g_intake.front());
      g_intake.pop_front();
    }
    std::error_code item_ec;
    if (fs::exists(spirv_dir / (item.name + ".spv"), item_ec) && VariantsOnDisk(item.name)) {
      {
        std::lock_guard lock(g_mutex);
        g_present.insert(item.name);
        g_pending.fetch_sub(1, std::memory_order_relaxed);
      }
      g_done_cv.notify_all();
      continue;
    }
    const fs::path bin = cache_dir / (item.name + ".bin");
    const fs::path bin_tmp = cache_dir / (item.name + ".bin.tmp");
    if (!fs::exists(bin, item_ec)) {
      bool wrote = false;
      if (FILE* f = std::fopen(bin_tmp.string().c_str(), "wb")) {
        wrote = std::fwrite(item.container.data(), 1, item.container.size(), f) == item.container.size();
        wrote = (std::fclose(f) == 0) && wrote;
      }
      if (wrote) fs::rename(bin_tmp, bin, item_ec);
      else fs::remove(bin_tmp, item_ec);
    }
    if (REXCVAR_GET(gtav_native_compile)) {
      Enqueue(item.name);
    } else {
      {
        std::lock_guard lock(g_mutex);
        g_pending.fetch_sub(1, std::memory_order_relaxed);
      }
      g_done_cv.notify_all();
    }
  }
}


void OnShaderCreated(const uint8_t* container, size_t size, uint64_t hash, bool pixel) {
  if (!REXCVAR_GET(gtav_native_compile) && !REXCVAR_GET(gtav_native_save_missing_shaders)) return;
  std::string name = fmt::format("{}_{:016X}", pixel ? "ps" : "vs", hash);
  std::lock_guard lock(g_mutex);
  if (!g_seen.insert(name).second) return;
  g_pending.fetch_add(1, std::memory_order_relaxed);
  if (!g_intake_started) {
    g_intake_started = true;
    std::thread(IntakeWorker).detach();
  }
  g_intake.push_back({std::move(name), std::vector<uint8_t>(container, container + size)});
  g_intake_cv.notify_one();
}

uint32_t PrecompileCachedShaders() {
  if (!REXCVAR_GET(gtav_native_compile)) return 0;
  PrepareSpirvDir();
  std::error_code ec;
  const fs::path cache = CacheDir();
  if (!fs::is_directory(cache, ec)) return 0;
  const fs::path spirv = SpirvDirPath();
  fs::create_directories(spirv, ec);
  uint32_t queued = 0;
  for (fs::directory_iterator it(cache, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code f_ec;
    if (!it->is_regular_file(f_ec) || f_ec) continue;
    const fs::path p = it->path();
    if (p.extension() != ".bin") continue;
    const std::string name = p.stem().string();
    if (name.rfind("ps_", 0) != 0 && name.rfind("vs_", 0) != 0) continue;
    if (fs::exists(spirv / (name + ".spv"), f_ec) && VariantsOnDisk(name)) continue;
    {
      std::lock_guard lock(g_mutex);
      if (!g_seen.insert(name).second) continue;
      g_pending.fetch_add(1, std::memory_order_relaxed);
    }
    Enqueue(name);
    queued++;
  }
  if (queued) REXLOG_INFO("[native] precompile: queued {} cached shaders missing SPIR-V", queued);
  return queued;
}

}  // namespace gtav::native
