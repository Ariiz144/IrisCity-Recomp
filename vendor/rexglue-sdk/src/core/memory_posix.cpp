/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay & Rien Gupta, 2026 - Adapted for ReXGlue runtime (POSIX + macOS)
 */

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>

#include <fcntl.h>

#include <rex/platform.h>

#if REX_PLATFORM_MAC
#include <mach/mach.h>
#if !REX_PLATFORM_IOS
#include <mach/mach_vm.h>
#endif
#include <mach/vm_region.h>
#endif  // REX_PLATFORM_MAC

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/platform.h>
#include <rex/string.h>

// macOS off_t is 64-bit with no *64 large-file variants; Linux keeps the
// explicit *64 forms for legacy 32-bit off_t distributions.
#if defined(__APPLE__)
#define rex_mmap64 mmap
#define rex_ftruncate64 ftruncate
#else
#define rex_mmap64 mmap64
#define rex_ftruncate64 ftruncate64
#endif

#if REX_PLATFORM_IOS
#include <mach/memory_entry.h>
#include <mach/memory_object_types.h>
#include <mach/vm_map.h>
#include <mach/vm_statistics.h>
#include <os/proc.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_STRING(ios_guest_memory, "file", "Memory",
                      "iPhone guest memory backing. file: a sparse file in tmp (its pages do not "
                      "count toward the app's memory limit, but iOS writes them to flash and reads "
                      "them back). anon: anonymous memory (stays in RAM, counts toward the limit). "
                      "phys: anonymous for the physical and image regions only. auto: anon when the "
                      "app starts with 3,000 MB or more to its limit (not a 4 GB phone)")
    .allowed({"file", "anon", "phys", "auto"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
#endif

#if REX_PLATFORM_ANDROID
#include <string.h>

#include <dlfcn.h>
#include <sys/ioctl.h>

#include <sys/mman.h>
#endif

namespace rex {
namespace memory {

// Convert a filesystem path to a valid shm_open name (must start with /, no other slashes).
// macOS enforces a 31-character total limit, so long names are folded from the full path rather
// than only the filename. This keeps equal filenames in different directories distinct.
static std::string MakeShmName(const std::filesystem::path& path) {
  std::string name = path.string();
  for (char& c : name) {
    if (c == '/') {
      c = '_';
    }
  }
  if (name.empty() || name[0] != '/') {
    name.insert(name.begin(), '/');
  }
#if REX_PLATFORM_MAC
  if (name.size() > 30) {
    const std::size_t h = std::hash<std::string>{}(name);
    char hash_buf[24];
    std::snprintf(hash_buf, sizeof(hash_buf), "/%016zx", h);
    name = hash_buf;
  }
#endif
  return name;
}


size_t page_size() {
  return getpagesize();
}
size_t allocation_granularity() {
  return page_size();
}

uint32_t ToPosixProtectFlags(PageAccess access) {
  switch (access) {
    case PageAccess::kNoAccess:
      return PROT_NONE;
    case PageAccess::kReadOnly:
      return PROT_READ;
    case PageAccess::kReadWrite:
      return PROT_READ | PROT_WRITE;
    case PageAccess::kExecuteReadOnly:
      return PROT_READ | PROT_EXEC;
    case PageAccess::kExecuteReadWrite:
      return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:
      assert_unhandled_case(access);
      return PROT_NONE;
  }
}

bool IsWritableExecutableMemorySupported() {
#if REX_PLATFORM_MAC
  // macOS enforces W^X on Apple Silicon. Shared file mappings cannot be both
  // writable and executable. The code cache must use separate RW and RX views.
  return false;
#else
  return true;
#endif
}

// TODO(tomc): this needs to go somewhere else. we should utilize the platform namespace more.
#if REX_PLATFORM_LINUX
namespace {

struct LinuxMapEntry {
  uintptr_t start = 0;
  uintptr_t end = 0;
  char perms[5] = {};
};

// Parse a line from /proc/self/maps into a LinuxMapEntry
static bool ParseProcMapsLine(const std::string& line, LinuxMapEntry& out) {
  out = LinuxMapEntry{};
  unsigned long long start = 0, end = 0;
  char perms[5] = {};
  const int matched = std::sscanf(line.c_str(), "%llx-%llx %4s", &start, &end, perms);
  if (matched < 3)
    return false;
  out.start = static_cast<uintptr_t>(start);
  out.end = static_cast<uintptr_t>(end);
  std::memcpy(out.perms, perms, sizeof(out.perms));
  return out.start < out.end;
}

// Find the mapping entry in /proc/self/maps that contains the given address
static bool FindEntryForAddress(void* address, LinuxMapEntry& out_entry) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(address);
  std::ifstream maps("/proc/self/maps");
  if (!maps.is_open())
    return false;
  std::string line;
  while (std::getline(maps, line)) {
    LinuxMapEntry e;
    if (!ParseProcMapsLine(line, e))
      continue;
    if (addr >= e.start && addr < e.end) {
      out_entry = e;
      return true;
    }
  }
  return false;
}

// Check if [base, base+length) is fully covered by existing mappings (no gaps)
static bool IsRangeFullyMapped(void* base_address, size_t length) {
  if (!base_address || length == 0)
    return false;

  const uintptr_t begin = reinterpret_cast<uintptr_t>(base_address);
  const uintptr_t end = begin + length;
  if (end < begin) {  // overflow check
    return false;
  }

  std::ifstream maps("/proc/self/maps");
  if (!maps.is_open())
    return false;

  uintptr_t cursor = begin;
  std::string line;
  while (std::getline(maps, line)) {
    LinuxMapEntry e;
    if (!ParseProcMapsLine(line, e))
      continue;
    if (e.end <= cursor)
      continue;
    if (e.start > cursor)
      return false;  // gap found
    cursor = e.end;
    if (cursor >= end)
      return true;
  }
  return cursor >= end;
}

// Convert /proc/self/maps permission chars to PageAccess
static PageAccess PermsToPageAccess(const char perms[5]) {
  const bool r = perms[0] == 'r';
  const bool w = perms[1] == 'w';
  const bool x = perms[2] == 'x';

  if (!r && !w && !x)
    return PageAccess::kNoAccess;
  if (x)
    return w ? PageAccess::kExecuteReadWrite : PageAccess::kExecuteReadOnly;
  return w ? PageAccess::kReadWrite : PageAccess::kReadOnly;
}

}  // namespace
#endif  // REX_PLATFORM_LINUX

void* AllocFixed(void* base_address, size_t length, AllocationType allocation_type,
                 PageAccess access) {
  // Emulates Windows VirtualAlloc behavior:
  // - Reserve: create PROT_NONE mapping to hold address space
  // - Commit on existing reservation: mprotect to enable access (EEXIST path)
  // - New allocation: mmap with MAP_FIXED_NOREPLACE (never silently replace)
  const uint32_t prot_requested = ToPosixProtectFlags(access);

  // Determine initial protection based on allocation type
  int prot_initial = 0;
  switch (allocation_type) {
    case AllocationType::kReserve:
      prot_initial = PROT_NONE;
      break;
    case AllocationType::kCommit:
    case AllocationType::kReserveCommit:
    default:
      prot_initial = static_cast<int>(prot_requested);
      break;
  }

    // On macOS, MAP_FIXED_NOREPLACE is unavailable. kCommit on a pre-reserved
    // range uses mprotect to avoid clobbering the existing reservation. Do not
    // widen sub-host-page requests here - higher-level guest heaps must reconcile
    // all guest permissions sharing a host page first.
#if REX_PLATFORM_MAC
  if (base_address != nullptr && allocation_type == AllocationType::kCommit) {
    const size_t host_page = page_size();
    const uintptr_t address = reinterpret_cast<uintptr_t>(base_address);
    if ((address % host_page) != 0 || (length % host_page) != 0) {
      return nullptr;
    }
    if (mprotect(base_address, length, static_cast<int>(prot_requested)) == 0) {
      return base_address;
    }
    return nullptr;
  }
#endif

  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if REX_PLATFORM_MAC
#if !REX_PLATFORM_IOS  // iOS refuses MAP_JIT without the JIT entitlement; nothing here executes.
  if (access == PageAccess::kExecuteReadWrite || access == PageAccess::kExecuteReadOnly) {
    flags |= MAP_JIT;
  }
#endif
  if (base_address) {
    flags |= MAP_FIXED;
  }
#elif defined(MAP_FIXED_NOREPLACE)
  if (base_address) {
    flags |= MAP_FIXED_NOREPLACE;
  }
#else
  if (base_address) {
    flags |= MAP_FIXED;
  }
#endif

  void* result = mmap(base_address, length, prot_initial, flags, -1, 0);
  if (result != MAP_FAILED) {
    return result;
  }
#if defined(MAP_FIXED_NOREPLACE) && REX_PLATFORM_LINUX
  // Handle EEXIST: address already has a mapping (e.g., from prior Reserve)
  // This is the "commit on existing reservation" path
  if (errno == EEXIST && base_address &&
      (allocation_type == AllocationType::kCommit ||
       allocation_type == AllocationType::kReserveCommit)) {
    // Verify the entire range is mapped before using mprotect
    if (IsRangeFullyMapped(base_address, length)) {
      if (mprotect(base_address, length, static_cast<int>(prot_requested)) == 0) {
        return base_address;
      }
    }
  }
#endif

  return nullptr;
}

bool DeallocFixed(void* base_address, size_t length, DeallocationType deallocation_type) {
  switch (deallocation_type) {
    case DeallocationType::kDecommit: {
      // Decommit: remove access first, then release physical pages
      if (mprotect(base_address, length, PROT_NONE) != 0) {
        return false;
      }
#if defined(MADV_DONTNEED)
      (void)madvise(base_address, length, MADV_DONTNEED);
#endif
      return true;
    }
    case DeallocationType::kRelease: {
      return munmap(base_address, length) == 0;
    }
    default:
      // how we get here? :(
      assert_always();
      return false;
  }
}

bool Protect(void* base_address, size_t length, PageAccess access, PageAccess* out_old_access) {
  if (out_old_access) {
    *out_old_access = PageAccess::kNoAccess;
  }

#if REX_PLATFORM_MAC
  // mprotect doesn't report the previous protection. Query the Mach region
  // before changing it so this matches VirtualProtect's out parameter.
  if (out_old_access) {
    size_t old_region_length = 0;
    QueryProtect(base_address, old_region_length, *out_old_access);
  }
#elif REX_PLATFORM_LINUX
  // NOTE(tomc): we may want to look at doing this differently. it should work for now
  //             but there is a TOCTOU window between reading and changing.
  //             This really shouldn't be an issue since VirtualProtect on Windows isn't truly
  //             atomic in a mutli-threaded process either, but it's something to be aware of.
  // Query old access before changing, if the caller needs it
  if (out_old_access) {
    LinuxMapEntry e;
    if (FindEntryForAddress(base_address, e)) {
      *out_old_access = PermsToPageAccess(e.perms);
    }
  }
#endif

  uint32_t prot = ToPosixProtectFlags(access);
  int ret = mprotect(base_address, length, prot);
  if (ret != 0) {
    REXSYS_ERROR("mprotect({}, 0x{:X}, {}) failed: {} ({})", base_address, length, prot,
                 strerror(errno), errno);
  }
  return ret == 0;
}

bool QueryProtect(void* base_address, size_t& length, PageAccess& access_out) {
#if REX_PLATFORM_MAC
  mach_vm_address_t address = reinterpret_cast<mach_vm_address_t>(base_address);
  mach_vm_size_t region_size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object_name;

#if REX_PLATFORM_IOS
  // mach_vm.h is unsupported in the iOS SDK; vm_region_64 is the same call with vm_* types.
  vm_address_t vm_address = static_cast<vm_address_t>(address);
  vm_size_t vm_size = 0;
  kern_return_t kr =
      vm_region_64(mach_task_self(), &vm_address, &vm_size, VM_REGION_BASIC_INFO_64,
                   reinterpret_cast<vm_region_info_t>(&info), &info_count, &object_name);
  address = vm_address;
  region_size = vm_size;
#else
  kern_return_t kr =
      mach_vm_region(mach_task_self(), &address, &region_size, VM_REGION_BASIC_INFO_64,
                     reinterpret_cast<vm_region_info_t>(&info), &info_count, &object_name);
#endif
  if (kr != KERN_SUCCESS) {
    return false;
  }
  if (address > reinterpret_cast<mach_vm_address_t>(base_address)) {
    return false;
  }

  length = static_cast<size_t>((address + region_size) -
                               reinterpret_cast<mach_vm_address_t>(base_address));

  if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) ==
      (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) {
    access_out = PageAccess::kExecuteReadWrite;
  } else if ((info.protection & (VM_PROT_READ | VM_PROT_EXECUTE)) ==
             (VM_PROT_READ | VM_PROT_EXECUTE)) {
    access_out = PageAccess::kExecuteReadOnly;
  } else if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE)) {
    access_out = PageAccess::kReadWrite;
  } else if (info.protection & VM_PROT_READ) {
    access_out = PageAccess::kReadOnly;
  } else {
    access_out = PageAccess::kNoAccess;
  }
  return true;
#elif !REX_PLATFORM_LINUX
  access_out = PageAccess::kNoAccess;
  length = 0;
  return false;
#else
  access_out = PageAccess::kNoAccess;
  length = 0;

  LinuxMapEntry e;
  if (!FindEntryForAddress(base_address, e)) {
    return false;
  }

  const uintptr_t addr = reinterpret_cast<uintptr_t>(base_address);
  length = static_cast<size_t>(e.end - addr);
  access_out = PermsToPageAccess(e.perms);

  return true;
#endif
}

#if REX_PLATFORM_IOS
namespace {
// The guest mapping's layout (system/xmemory.cpp, map_info): offsets [0, 2 GB) back the two
// virtual heaps (one view each), [2 GB, 2 GB + 256 MB) the image region (two views) and
// [4 GB, 4 GB + 512 MB + one granule) the physical region (five views). The two aliased regions
// need a shared object; the heaps can be plain private memory.
constexpr size_t kIosImageOffset = 0x80000000ull;
constexpr size_t kIosImageSize = 0x10000000ull;
constexpr size_t kIosPhysicalOffset = 0x100000000ull;
struct IosGuestMemory {
  int fd = -1;   // the guest mapping's backing file, once created
  int mode = 0;  // 0 file, 1 phys (image + physical anonymous), 2 anon (the heaps too)
  mach_port_t image = MACH_PORT_NULL;
  mach_port_t physical = MACH_PORT_NULL;
  size_t physical_size = 0;
} g_ios_guest;

mach_port_t IosNamedEntry(size_t size, const char* what) {
  // Ledger-tagged first: the object's pages are then charged to the app once, however many views
  // map them (a plain shared object is charged per mapping that touches a page).
  for (int tagged = 1; tagged >= 0; --tagged) {
    memory_object_size_t entry_size = size;
    mach_port_t entry = MACH_PORT_NULL;
    kern_return_t kr = mach_make_memory_entry_64(
        mach_task_self(), &entry_size, 0,
        MAP_MEM_NAMED_CREATE | (tagged ? MAP_MEM_LEDGER_TAGGED : 0) | VM_PROT_READ | VM_PROT_WRITE,
        &entry, MACH_PORT_NULL);
    if (kr == KERN_SUCCESS && entry != MACH_PORT_NULL && entry_size >= size) {
      kern_return_t own = tagged ? mach_memory_entry_ownership(entry, mach_task_self(),
                                                               VM_LEDGER_TAG_DEFAULT, 0)
                                 : KERN_SUCCESS;
      REXSYS_INFO("guest memory: {} entry of {} MB created ({}, ownership call {})", what,
                  size >> 20, tagged ? "ledger-tagged" : "untagged", own);
      return entry;
    }
    if (entry != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), entry);
    REXSYS_WARN("guest memory: {} entry of {} MB failed ({}): kr {}", what, size >> 20,
                tagged ? "ledger-tagged" : "untagged", kr);
  }
  return MACH_PORT_NULL;
}

// Called once the backing file exists. Only the guest address space itself (4 GB + the physical
// view) takes the anonymous option; any failure leaves the file in charge.
void IosChooseGuestMemory(int fd, size_t length) {
  if (g_ios_guest.fd >= 0 || length < kIosPhysicalOffset + 0x20000000ull) return;
  std::string want = REXCVAR_GET(ios_guest_memory);
  const size_t headroom_mb = static_cast<size_t>(os_proc_available_memory()) >> 20;
  const std::string asked = want;
  // iPhone 13 mini (4 GB, 2,336 MB of headroom at start), 11-27: anon ended the page-ins of the
  // file (114-624 a second walking around -> 2-16) but cost 280 MB of footprint (1,993 MB after
  // 3.5 minutes, 354 MB left) and gave no frame rate. So auto leaves 4 GB phones on the file; the
  // 3,000 MB line for larger ones is not measured.
  if (want == "auto") want = headroom_mb >= 3000 ? "anon" : "file";
  int mode = want == "anon" ? 2 : want == "phys" ? 1 : 0;
  if (mode) {
    g_ios_guest.physical_size = length - kIosPhysicalOffset;
    g_ios_guest.image = IosNamedEntry(kIosImageSize, "image");
    g_ios_guest.physical = IosNamedEntry(g_ios_guest.physical_size, "physical");
    if (g_ios_guest.image == MACH_PORT_NULL || g_ios_guest.physical == MACH_PORT_NULL) {
      if (g_ios_guest.image != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), g_ios_guest.image);
      if (g_ios_guest.physical != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), g_ios_guest.physical);
      g_ios_guest.image = g_ios_guest.physical = MACH_PORT_NULL;
      mode = 0;
    }
  }
  g_ios_guest.mode = mode;
  g_ios_guest.fd = fd;
  REXSYS_INFO("guest memory: {} (--ios_guest_memory={}; {} MB of headroom at start)",
              mode == 2 ? "anon" : mode == 1 ? "phys" : "file", asked, headroom_mb);
}
}  // namespace
#endif  // REX_PLATFORM_IOS

FileMappingHandle CreateFileMappingHandle(const std::filesystem::path& path, size_t length,
                                          PageAccess access, bool commit) {
#if REX_PLATFORM_ANDROID
  // memfd (API 30+, the minimum this port targets): anonymous, sparse until written, like the
  // /dev/shm file on Linux. Grows with ftruncate; nothing to unlink.
  (void)access;
  (void)commit;
  int fd = memfd_create(path.filename().c_str(), MFD_CLOEXEC);
  if (fd < 0) {
    return kFileMappingHandleInvalid;
  }
  if (ftruncate64(fd, static_cast<off64_t>(length)) != 0) {
    close(fd);
    return kFileMappingHandleInvalid;
  }
  return static_cast<FileMappingHandle>(fd);
#elif REX_PLATFORM_IOS
  // The iOS sandbox denies shm_open: back the guest memory with a sparse file in the app's tmp
  // directory instead, unlinked at once (the fd keeps it alive; a crash leaves nothing behind).
  // The views alias it with MAP_SHARED exactly as they would a shm object.
  (void)access;
  (void)commit;
  const char* tmp_dir = std::getenv("TMPDIR");
  std::filesystem::path backing = std::filesystem::path(tmp_dir ? tmp_dir : "/tmp") / path.filename();
  int fd = open(backing.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    REXSYS_ERROR("guest memory backing file {} failed: {}", backing.string(), strerror(errno));
    return kFileMappingHandleInvalid;
  }
  unlink(backing.c_str());
  if (ftruncate(fd, static_cast<off_t>(length)) != 0) {
    REXSYS_ERROR("guest memory backing file truncate to 0x{:X} failed: {}", length, strerror(errno));
    close(fd);
    return kFileMappingHandleInvalid;
  }
  IosChooseGuestMemory(fd, length);
  return static_cast<FileMappingHandle>(fd);
#else
  int oflag;
  switch (access) {
    case PageAccess::kNoAccess:
      oflag = 0;
      break;
    case PageAccess::kReadOnly:
    case PageAccess::kExecuteReadOnly:
      oflag = O_RDONLY;
      break;
    case PageAccess::kReadWrite:
    case PageAccess::kExecuteReadWrite:
      oflag = O_RDWR;
      break;
    default:
      assert_always();
      return kFileMappingHandleInvalid;
  }
  oflag |= O_CREAT;
  auto full_path = MakeShmName(path);
  int ret = shm_open(full_path.c_str(), oflag, 0777);
  if (ret < 0) {
    return kFileMappingHandleInvalid;
  }
  if (rex_ftruncate64(ret, static_cast<off_t>(length)) != 0) {
    close(ret);
    shm_unlink(full_path.c_str());
    return kFileMappingHandleInvalid;
  }
  // Nothing opens the object by name again: unlink it now, so its memory goes with the last fd and
  // mapping. Unlinked only at a clean shutdown, every killed or crashed run left its guest memory
  // behind until reboot (it filled 30 GB of swap on an 8 GB Mac).
  shm_unlink(full_path.c_str());
  return static_cast<FileMappingHandle>(ret);
#endif
}

void CloseFileMappingHandle(FileMappingHandle handle, const std::filesystem::path& path) {
#if REX_PLATFORM_IOS
  if (static_cast<int>(handle) == g_ios_guest.fd) {
    if (g_ios_guest.image != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), g_ios_guest.image);
    if (g_ios_guest.physical != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), g_ios_guest.physical);
    g_ios_guest = {};
  }
#endif
  close(static_cast<int>(handle));
#if !REX_PLATFORM_ANDROID && !REX_PLATFORM_IOS
  auto full_path = MakeShmName(path);
  shm_unlink(full_path.c_str());
#endif
}

void* MapFileView(FileMappingHandle handle, void* base_address, size_t length, PageAccess access,
                  size_t file_offset) {
  // file_offset must be page-aligned
  const size_t page = page_size();
  if (file_offset % page != 0) {
    return nullptr;
  }

#if REX_PLATFORM_IOS
  // Anonymous guest memory (--ios_guest_memory): the aliased regions come from their named
  // entries, the heaps from private memory; whatever is left stays on the file.
  if (g_ios_guest.mode && static_cast<int>(handle) == g_ios_guest.fd && base_address) {
    mach_port_t entry = MACH_PORT_NULL;
    size_t entry_offset = 0;
    if (file_offset >= kIosPhysicalOffset &&
        file_offset + length <= kIosPhysicalOffset + g_ios_guest.physical_size) {
      entry = g_ios_guest.physical;
      entry_offset = file_offset - kIosPhysicalOffset;
    } else if (file_offset >= kIosImageOffset &&
               file_offset + length <= kIosImageOffset + kIosImageSize) {
      entry = g_ios_guest.image;
      entry_offset = file_offset - kIosImageOffset;
    }
    if (entry != MACH_PORT_NULL) {
      vm_address_t address = reinterpret_cast<vm_address_t>(base_address);
      const vm_prot_t prot = static_cast<vm_prot_t>(ToPosixProtectFlags(access)) &
                             (VM_PROT_READ | VM_PROT_WRITE);
      kern_return_t kr = vm_map(mach_task_self(), &address, length, 0,
                                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, entry_offset, FALSE,
                                prot, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
      if (kr != KERN_SUCCESS || address != reinterpret_cast<vm_address_t>(base_address)) {
        REXSYS_ERROR("guest memory: vm_map of 0x{:X} bytes at offset 0x{:X} failed: kr {}", length,
                     file_offset, kr);
        return nullptr;
      }
      return base_address;
    }
    if (g_ios_guest.mode == 2 && file_offset + length <= kIosImageOffset) {
      void* heap = mmap(base_address, length, ToPosixProtectFlags(access),
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
      return heap == MAP_FAILED ? nullptr : heap;
    }
  }
#endif

  int flags = MAP_SHARED;

  // For file views, we need MAP_FIXED to replace existing reservations.
  // The emulator reserves address space first, then maps file views into it.
  // MAP_FIXED_NOREPLACE would fail with EEXIST in this case.
  if (base_address) {
    flags |= MAP_FIXED;
  }

  uint32_t prot = ToPosixProtectFlags(access);
  void* result = rex_mmap64(base_address, length, prot, flags, static_cast<int>(handle),
                            static_cast<off_t>(file_offset));
  if (result == MAP_FAILED) {
    return nullptr;
  }

  // Verify we got the address we asked for
  if (base_address && result != base_address) {
    munmap(result, length);
    return nullptr;
  }

  return result;
}

bool UnmapFileView(FileMappingHandle handle, void* base_address, size_t length) {
  return munmap(base_address, length) == 0;
}

}  // namespace memory
}  // namespace rex
