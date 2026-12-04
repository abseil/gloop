// Copyright 2026 Google LLC.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Removing the following header is prohibited as it can introduce undefined
// behavior.
// clang-format off
#include "gloop/enforce_gloop_support.h"
// clang-format on

#include "gloop/util/symbolize/symbolize.h"

#include <utility>

#include "absl/base/attributes.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"

#if __ELF__
#include <elf.h>
#include <link.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ios>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22  // Linux 5.14+
#endif
#endif  // __linux__

#include "absl/algorithm/container.h"
#include "absl/base/call_once.h"
#include "absl/base/no_destructor.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/debugging/internal/symbolize.h"
#include "absl/debugging/internal/vdso_support.h"
#include "absl/flags/flag.h"
#include "absl/memory/memory.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "gloop/base/arena.h"
#include "gloop/base/proc_maps.h"
#include "gloop/util/coding/shrunk-array.h"
#include "gloop/util/symbolize/demangle.h"
#if __ELF__
#include "gloop/util/symbolize/elf_reader.h"
#endif
#include "gloop/util/symbolize/symbolize-inl.h"

// SymbolMap copies string names into an arena, since we don't want to
// free anything until the SymbolMap is destroyed. We make a copy of
// symbol names so we can un-mmap the files once we're done extracting
// symbols. The copy behavior for GetCached is controlled by
// symbol_map_copy_names flag (see comment below).
static const int kNameArenaBlockSize = 64 << 10;  // 64K

// When symbol_map_copy_names is false, we keep a read-only mappings into
// STRTABs (.strtab and .dynstr sections) of every ELF binary loaded into the
// process. This reduces overall memory requirement, but may increase overall
// VM size of the process, especially one with lots of shared libraries.
//
// Note that changing this flag after the first call to SymbolMap::GetCached
// has no effect.
ABSL_RETIRED_FLAG(bool, symbol_map_copy_names, false,
                  "Copy symbol names into private arena.");

// We use level 0 in tests because:
// 1. Compressing symbol table in tests is generally a waste of CPU, and
// 2. Tests that run in fastbuild mode get un-optimized compression code,
//    and can trigger flaky timeouts.
// We use level 0 in non-opt builds because non-opt binary is likely being
// used interactively or for debugging, and binary startup time matters.
// See b/119699200.
namespace {
int GetCompressionLevel() {
  if (getenv("TEST_SRCDIR") != nullptr) return 0;  // unit test
#ifdef DEBUG  // Note: this is file is optimized in all builds,
              // so we can't key off __OPTIMIZE__ here (as it's always on).
  return 0;   // non-opt build
#endif
  return 3;
}
}  // namespace

// Please raise a bug on http://b/issues/new?component=27794 if you need to
// disable (or reduce the level of) symbol map compression.
ABSL_FLAG(int, symbol_map_compression_level, GetCompressionLevel(),
          "Compression level of SymbolMap information; 0 = off, 1..3 "
          "inclusive are increasing levels of compression.");

// Declared extern and weak so will be null if dlopen_with_offset isn't linked
// into the binary. This avoids carrying a build-time dependency on
// dlopen_with_offset.
namespace dlopen_with_offset {
extern absl::StatusOr<std::string> ABSL_ATTRIBUTE_WEAK
    GetDlFdPath(absl::string_view);
}

namespace util {
static std::atomic<SymbolMap*> g_cached_symbol_map = nullptr;
static absl::once_flag once;

struct GeneratedLibrary {
  std::string elf_name;
  uint64_t map_beg;
  uint64_t map_end;
  uint64_t map_offset;
  GeneratedLibrary(std::string name, uint64_t beg, uint64_t end,
                   uint64_t offset)
      : elf_name(name), map_beg(beg), map_end(end), map_offset(offset) {}
};

static std::vector<GeneratedLibrary>* g_genlibs = nullptr;

void SymbolMap::AddGeneratedLibrary(std::string elf_name, uint64_t map_beg,
                                    uint64_t map_end, uint64_t map_offset) {
  if (g_genlibs == nullptr) {
    g_genlibs = new std::vector<GeneratedLibrary>;
  }
  g_genlibs->emplace_back(elf_name, map_beg, map_end, map_offset);
}

namespace {

// Below this threshold of named executable mappings, eager SymbolMap::GetCached
// is fast and avoids double-parsing the main binary in statically linked
// servers that later call SymbolMap::GetCached().
constexpr size_t kDefaultOnDemandMinMappings = 64;

std::atomic<bool> g_global_init_started{false};
std::atomic<size_t> g_on_demand_min_mappings{kDefaultOnDemandMinMappings};
std::atomic<size_t> g_on_demand_load_count{0};

void ResolveFromSymbolMap(const SymbolMap& symbol_map,
                          absl::Span<void* const> stack, bool demangle,
                          std::vector<std::string>& out) {
  out.clear();
  out.reserve(stack.size());
  for (void* const pc : stack) {
    const uint64_t pos = reinterpret_cast<uintptr_t>(pc) - 1;
    if (demangle) {
      out.push_back(symbol_map.GetDemangledSymbolAtPosition(pos));
    } else {
      const char* const name = symbol_map.GetSymbolAtPosition(pos);
      out.emplace_back(name != nullptr ? name : "");
    }
  }
}

class LazySymbolCache {
 public:
  enum class ResolveStatus {
    kResolved,
    kNeedsLoad,
    kDisabled,
  };

  struct MappedRange {
    uint64_t start = 0;
    uint64_t end = 0;
    // Running maximum of `end` over ranges_[0..i] so binary-search lookups
    // handle nested or overlapping ranges in O(log N) time.
    uint64_t max_end = 0;
    // Non-owning pointer into `partial_maps_` (a partially populated SymbolMap
    // covering only the executable mappings loaded in that on-demand pass), or
    // nullptr for negative-cached non-symbolizable VMA ranges (e.g. JIT rwxp or
    // anonymous mappings).
    const SymbolMap* symbols = nullptr;
  };

  // Attempts to resolve every frame in `stack` under a shared reader lock.
  // On kResolved, `out` contains raw (mangled) symbol names for all frames.
  // On kNeedsLoad, `missed` contains unique sorted query addresses (pc - 1)
  // that are neither covered by `ranges_` nor negative-cached in
  // `unmapped_pcs_`.
  // On kDisabled, global SymbolMap initialization has started and the caller
  // must defer to SymbolMap::GetCached().
  ResolveStatus TryResolve(absl::Span<void* const> stack,
                           std::vector<std::string>& out,
                           std::vector<uint64_t>& missed) const {
    absl::ReaderMutexLock lock(mu_);
    if (disabled_) return ResolveStatus::kDisabled;

    missed.clear();
    out.clear();
    out.reserve(stack.size());
    for (void* const pc : stack) {
      const uint64_t pos = reinterpret_cast<uintptr_t>(pc) - 1;
      if (const MappedRange* const range = FindRangeLocked(pos);
          range != nullptr) {
        if (missed.empty()) {
          const char* const name = LookupSymbol(*range, pos);
          out.emplace_back(name != nullptr ? name : "");
        }
      } else if (unmapped_pcs_.contains(pos)) {
        if (missed.empty()) {
          out.emplace_back();
        }
      } else {
        missed.push_back(pos);
      }
    }
    if (missed.empty()) return ResolveStatus::kResolved;
    absl::c_sort(missed);
    missed.erase(std::unique(missed.begin(), missed.end()), missed.end());
    return ResolveStatus::kNeedsLoad;
  }

  // Publishes `partial` (covering `loaded_ranges`), records
  // `unsymbolizable_ranges` as negative ranges, negative-caches any remaining
  // uncovered `queried_addrs`, and resolves `stack` under the writer lock.
  // Returns kDisabled if ClearAndDisable() ran while PopulateSymbols() was in
  // flight (dropping `partial` immediately without retaining it).
  ResolveStatus PublishAndResolve(
      std::unique_ptr<SymbolMap> partial,
      absl::Span<const internal::AddressRange> loaded_ranges,
      absl::Span<const internal::AddressRange> unsymbolizable_ranges,
      absl::Span<const uint64_t> queried_addrs, absl::Span<void* const> stack,
      std::vector<std::string>& out) {
    absl::WriterMutexLock lock(mu_);
    if (disabled_) return ResolveStatus::kDisabled;

    if (!loaded_ranges.empty() || !unsymbolizable_ranges.empty()) {
      ranges_.reserve(ranges_.size() + loaded_ranges.size() +
                      unsymbolizable_ranges.size());
      if (!loaded_ranges.empty()) {
        const SymbolMap* const map = partial.get();
        partial_maps_.push_back(std::move(partial));
        for (const internal::AddressRange& range : loaded_ranges) {
          ranges_.push_back(MappedRange{
              .start = range.start, .end = range.end, .symbols = map});
        }
      }
      for (const internal::AddressRange& range : unsymbolizable_ranges) {
        ranges_.push_back(MappedRange{
            .start = range.start, .end = range.end, .symbols = nullptr});
      }
      absl::c_sort(ranges_, [](const MappedRange& a, const MappedRange& b) {
        return std::tie(a.start, a.end) < std::tie(b.start, b.end);
      });
      // Coalesce strictly overlapping ranges with the same backing SymbolMap
      // (e.g. nested hugepage_text / --mlock_style ranges) without merging
      // distinct adjacent DSOs, and compute prefix max_end for O(log N) lookup.
      size_t write_index = 0;
      uint64_t running_max_end = 0;
      for (const MappedRange& range : ranges_) {
        if (write_index != 0 &&
            ranges_[write_index - 1].symbols == range.symbols &&
            range.start < ranges_[write_index - 1].end) {
          ranges_[write_index - 1].end =
              std::max(ranges_[write_index - 1].end, range.end);
        } else {
          ranges_[write_index++] = range;
        }
        running_max_end =
            std::max(running_max_end, ranges_[write_index - 1].end);
        ranges_[write_index - 1].max_end = running_max_end;
      }
      ranges_.resize(write_index);
    }

    constexpr size_t kMaxUnmappedPcs = 4096;
    for (uint64_t pos : queried_addrs) {
      if (unmapped_pcs_.size() < kMaxUnmappedPcs &&
          FindRangeLocked(pos) == nullptr) {
        unmapped_pcs_.insert(pos);
      }
    }

    out.clear();
    out.reserve(stack.size());
    for (void* const pc : stack) {
      const uint64_t pos = reinterpret_cast<uintptr_t>(pc) - 1;
      const MappedRange* const range = FindRangeLocked(pos);
      const char* const name =
          range != nullptr ? LookupSymbol(*range, pos) : nullptr;
      out.emplace_back(name != nullptr ? name : "");
    }
    return ResolveStatus::kResolved;
  }

  // Serializes cold PopulateSymbols() loads without blocking warm readers.
  absl::Mutex& load_mutex() { return load_mu_; }

  bool has_loaded_mappings() const {
    absl::ReaderMutexLock lock(mu_);
    return !partial_maps_.empty();
  }

  // Drops all partially populated SymbolMaps and prevents future publishes.
  // Called by SymbolMap::OnceInit() before building the global SymbolMap so
  // lazy tables are never retained alongside the full table.
  void ClearAndDisable() {
    absl::WriterMutexLock lock(mu_);
    disabled_ = true;
    ranges_.clear();
    ranges_.shrink_to_fit();
    absl::flat_hash_set<uint64_t>().swap(unmapped_pcs_);
    partial_maps_.clear();
    partial_maps_.shrink_to_fit();
  }

 private:
  static const char* LookupSymbol(const MappedRange& range, uint64_t pos) {
    if (range.symbols == nullptr) return nullptr;
    const char* name = nullptr;
    uint64_t sym_start = 0;
    uint64_t sym_size = 0;
    if (!range.symbols->GetSymbolInfoAtPosition(pos, &name, &sym_start,
                                                &sym_size)) {
      return nullptr;
    }
    // A zero-size symbol (e.g. assembly labels in libc) from a lower-addressed
    // DSO in the same partial SymbolMap must not bleed into this mapping.
    if (sym_size == 0 && sym_start < range.start) return nullptr;
    return name;
  }

  const MappedRange* FindRangeLocked(uint64_t pos) const
      ABSL_SHARED_LOCKS_REQUIRED(mu_) {
    auto it = absl::c_upper_bound(ranges_, pos,
                                  [](uint64_t addr, const MappedRange& range) {
                                    return addr < range.start;
                                  });
    const MappedRange* negative_match = nullptr;
    while (it != ranges_.begin()) {
      --it;
      if (it->start <= pos && pos < it->end) {
        if (it->symbols != nullptr) return &*it;
        negative_match = &*it;
      }
      if (it->max_end <= pos) break;
    }
    return negative_match;
  }

  absl::Mutex load_mu_;
  mutable absl::Mutex mu_;
  bool disabled_ ABSL_GUARDED_BY(mu_) = false;
  // Partially populated SymbolMaps, each covering only the executable mappings
  // indexed into `ranges_`.
  std::vector<std::unique_ptr<SymbolMap>> partial_maps_ ABSL_GUARDED_BY(mu_);
  std::vector<MappedRange> ranges_ ABSL_GUARDED_BY(mu_);
  absl::flat_hash_set<uint64_t> unmapped_pcs_ ABSL_GUARDED_BY(mu_);
};

LazySymbolCache& LazyCache() {
  static absl::NoDestructor<LazySymbolCache> cache;
  return *cache;
}

}  // namespace

// static
void SymbolMap::OnceInit() {
  CHECK(!IsCacheInitialized());  // Paranoia.
  // Stop on-demand callers from populating new partial maps and drop any
  // existing ones before building the full table so peak RAM never holds both.
  g_global_init_started.store(true, std::memory_order_release);
  LazyCache().ClearAndDisable();

  // Get the flag and map outside of any locks (b/36422185#comment21).
  const int compression_level =
      absl::GetFlag(FLAGS_symbol_map_compression_level);
  auto symbol_map =
      SymbolMap::CreateInternal(/*copy_symbol_names=*/false, compression_level);
  g_cached_symbol_map.store(symbol_map.release(), std::memory_order_release);
}

namespace internal {
std::vector<std::string> GetSymbolsAtPositionsOnDemand(
    absl::Span<void* const> stack, bool demangle) {
  std::vector<std::string> out;
  if (stack.empty()) return out;

#if __ELF__
  bool use_global = g_global_init_started.load(std::memory_order_acquire);
  if (!use_global) {
    LazySymbolCache& cache = LazyCache();
    std::vector<uint64_t> missed;
    LazySymbolCache::ResolveStatus status =
        cache.TryResolve(stack, out, missed);
    if (status == LazySymbolCache::ResolveStatus::kNeedsLoad) {
      // Read the flag outside of any locks.
      const int compression_level =
          absl::GetFlag(FLAGS_symbol_map_compression_level);
      absl::MutexLock load_lock(cache.load_mutex());
      status = cache.TryResolve(stack, out, missed);
      if (status == LazySymbolCache::ResolveStatus::kNeedsLoad) {
        const size_t min_mappings =
            cache.has_loaded_mappings()
                ? 0
                : g_on_demand_min_mappings.load(std::memory_order_relaxed);
        // Copy symbol names into the partial map's arena so ElfReader unmaps
        // .strtab/.dynstr immediately instead of leaking VMAs when the lazy
        // cache is cleared in OnceInit().
        auto partial = absl::WrapUnique(
            new SymbolMap(/*copy_symbol_names=*/true, compression_level));
        std::vector<AddressRange> loaded_ranges;
        std::vector<AddressRange> unsymbolizable_ranges;
        g_on_demand_load_count.fetch_add(1, std::memory_order_relaxed);
        if (SymbolMap::PopulateSymbols(*partial, missed, min_mappings,
                                       &loaded_ranges,
                                       &unsymbolizable_ranges)) {
          status = cache.PublishAndResolve(std::move(partial), loaded_ranges,
                                           unsymbolizable_ranges, missed, stack,
                                           out);
        } else {
          status = LazySymbolCache::ResolveStatus::kDisabled;
        }
      }
    }
    use_global = (status == LazySymbolCache::ResolveStatus::kDisabled);
  }
  if (use_global) {
    ResolveFromSymbolMap(SymbolMap::GetCached(), stack, demangle, out);
    return out;
  }

  if (demangle) {
    for (std::string& name : out) {
      if (name.empty()) continue;
      std::string demangled;
      util::DemangleToString(name.c_str(), &demangled);
      name = std::move(demangled);
    }
  }
  return out;
#else
  ResolveFromSymbolMap(SymbolMap::GetCached(), stack, demangle, out);
  return out;
#endif  // __ELF__
}

size_t SetOnDemandMinMappingsForTesting(size_t min_mappings) {
  return g_on_demand_min_mappings.exchange(min_mappings,
                                           std::memory_order_relaxed);
}

size_t OnDemandLoadCountForTesting() {
  return g_on_demand_load_count.load(std::memory_order_relaxed);
}
}  // namespace internal

// static
const SymbolMap& SymbolMap::GetCached() {
  absl::call_once(once, &SymbolMap::OnceInit);
  return *g_cached_symbol_map.load(std::memory_order_acquire);
}

bool SymbolMap::IsCacheInitialized() {
  return g_cached_symbol_map.load(std::memory_order_acquire) != nullptr;
}

std::unique_ptr<SymbolMap> SymbolMap::CreateInternal(bool copy_symbol_names,
                                                     int compression_level) {
  auto symbols =
      absl::WrapUnique(new SymbolMap(copy_symbol_names, compression_level));
  PopulateSymbols(*symbols);
  return symbols;
}

SymbolMap* SymbolMap::GetEmpty(int compression_level) {
  return new SymbolMap(/*copy_symbol_names*/ true, compression_level);
}

SymbolMap::SymbolMap(bool copy_symbol_names, int symbol_map_compression_level)
    : name_arena_(copy_symbol_names ? new UnsafeArena(kNameArenaBlockSize)
                                    : nullptr),
      copy_symbol_names_(copy_symbol_names),
      symbol_map_compression_level_(
          std::max(std::min(symbol_map_compression_level, 3), 0)) {
  DCHECK_GE(symbol_map_compression_level, 0);
  DCHECK_LE(symbol_map_compression_level, 3);
}

int SymbolMap::num_symbols() const {
  EnsureFinalized();
  if (symbol_map_compression_level_ == 0) {
    return symbols_.size();
  } else {
    return name_shrunk_array_.size();
  }
}

size_t SymbolMap::bytes_allocated() const {
  EnsureFinalized();
  const size_t names_size =
      name_arena_ ? name_arena_->status().bytes_allocated() : 0;
  return names_size + symbols_.capacity() * sizeof(symbols_[0]) +
         name_shrunk_array_.shrunk_array_byte_length() +
         addr_shrunk_array_.shrunk_array_byte_length() +
         size_shrunk_array_.shrunk_array_byte_length() +
         addr_block_bases_.capacity() * sizeof(addr_block_bases_[0]) +
         addr_overflow_.capacity() * sizeof(addr_overflow_[0]);
}

bool SymbolMap::AddSymbol(const char* name, const char* section_end,
                          uint64_t start, uint64_t size) {
  // We only verify that `name` is NUL-terminated when `copy_symbol_names_` is
  // true. It's important not to treat `name` as a C-strring until that's done.
  const void* unverified_name = static_cast<const void*>(name);

  if (section_end <= name) {
    LOG(ERROR) << "Rejecting invalid symbol: " << unverified_name
               << " is past string section end: "
               << static_cast<const void*>(section_end);
    return false;
  }
  if (name == nullptr || start + size < start) {
    LOG(ERROR) << "Rejecting invalid symbol: " << unverified_name
               << " start=" << std::hex << start << " size: " << size;
    return false;
  }
  CHECK(!finalized_) << " already finalized";
  VLOG(10) << "[" << std::hex << start << ", " << std::hex << start + size
           << "): " << unverified_name;

  if (copy_symbol_names_) {
    const void* p_name_end = memchr(name, '\0', section_end - name);
    if (p_name_end == nullptr) {
      LOG(ERROR) << "Rejecting invalid symbol: name not NUL-terminated within ["
                 << unverified_name << ", "
                 << static_cast<const void*>(section_end) << ") range";
      return false;
    }
    size_t name_size = 0;  // Includes terminating NUL
    if (const char* dot = strchr(name, '.')) {
      // Name like foo.part.14 or bar.clone.1
      // The demangler removes them, so should we.
      name_size = dot - name + 1;
      char* name2 = name_arena_->Memdup(name, name_size);
      name2[name_size - 1] = '\0';
      name = name2;
    } else {
      name_size = reinterpret_cast<const char*>(p_name_end) - name + 1;
      name = name_arena_->Memdup(name, name_size);
    }
    const auto it = names_.find(name);
    if (it == names_.end()) {
      names_.insert(name);
    } else {
      name_arena_->Free(const_cast<char*>(name), name_size);
      name = it->data();
    }
  }
  symbols_.emplace_back(name, start, size);
  return true;
}

void SymbolMap::ReserveAdditionalSymbols(size_t count) {
  // PopulateSymbols() sorts mapped images by path (with the vDSO last), so the
  // main executable usually comes before system shared libraries (e.g. /lib or
  // /usr/lib). Scaling headroom with `count` (~1.6%, clamped to [64, 16384])
  // avoids over-allocating on small or stripped binaries (keeping slack at
  // 64 symbols = 1.5 KiB, enough for the ~10 vDSO symbols) while giving a
  // larger main executable (>= ~320K symbols) up to 16384 symbols (384 KiB) of
  // slack so subsequent libc/libm DSOs (glibc 2.27 has ~4,600-4,900 symbols)
  // and the vDSO usually fit without copying a multi-MB buffer.
  constexpr size_t kMinReserveHeadroom = 64;
  constexpr size_t kMaxReserveHeadroom = 16384;
  constexpr size_t kReserveHeadroomDivisor = 64;
  const size_t headroom = std::clamp(count / kReserveHeadroomDivisor,
                                     kMinReserveHeadroom, kMaxReserveHeadroom);
  const size_t needed = symbols_.size() + count + headroom;
  if (needed > symbols_.capacity()) {
    constexpr size_t kMinGrowthDivisor = 2;  // 1.5x minimum growth.
    symbols_.reserve(std::max(
        needed, symbols_.capacity() + symbols_.capacity() / kMinGrowthDivisor));
  }
}

namespace {

#ifdef __linux__
// Pages in the memory page at address `page`, if it isn't resident already.
// Returns false if reading that page would fault, and true otherwise.
bool PrefaultPage(uintptr_t page, size_t page_size) {
  if (madvise(reinterpret_cast<void*>(page), page_size, MADV_POPULATE_READ) ==
      0) {
    return true;
  }
  switch (errno) {
    case EFAULT:  // Reading would raise SIGBUS (e.g. on an I/O error).
#ifdef EHWPOISON
    case EHWPOISON:  // The page is hardware-poisoned.
#endif
    case ENOMEM:  // Not mapped, or no memory to page it in.
      return false;
    default:
      // Most likely EINVAL from kernels older than 5.14, which don't support
      // MADV_POPULATE_READ. Let the caller read the page directly.
      return true;
  }
}
#endif  // __linux__

// Returns false if reading the NUL-terminated string at `str` would fault, and
// true otherwise.
//
// Without copy_symbol_names_, symbol names point into read-only file mappings
// of string tables, which are paged in only when a name is first read. If the
// storage behind such a file starts failing after the mapping was created (e.g.
// a disk or a network block device returns I/O errors), that first read raises
// SIGBUS. MADV_POPULATE_READ reports such failures as an error instead.
#ifdef __linux__
bool CanReadString(const char* str) {
  const int saved_errno = errno;
  const uintptr_t page_size = getpagesize();
  bool readable = true;
  for (uintptr_t page = reinterpret_cast<uintptr_t>(str) & ~(page_size - 1);;
       page += page_size) {
    if (!PrefaultPage(page, page_size)) {
      readable = false;
      break;
    }
    const char* const begin =
        std::max(str, reinterpret_cast<const char*>(page));
    const char* const end = reinterpret_cast<const char*>(page + page_size);
    if (absl::StrContains(absl::string_view(begin, end - begin), '\0')) break;
  }
  errno = saved_errno;
  return readable;
}
#else
bool CanReadString(const char* /*str*/) { return true; }
#endif  // __linux__

}  // namespace

bool SymbolMap::GetSymbolInfoAtPosition(uint64_t pos, const char** name,
                                        uint64_t* start, uint64_t* size) const {
  EnsureFinalized();

  // Find the symbol which starts strictly after the given
  // position, then back up one symbol.
  size_t index = 0;
  if (symbol_map_compression_level_ == 0) {
    index =
        std::upper_bound(symbols_.begin(), symbols_.end(), pos, SymbolCmp()) -
        symbols_.begin();
  } else {
    index = UpperBoundAddr(pos);
  }
  if (index == 0) return false;
  --index;

  // If the symbol has no size information, we assume that "pos" is
  // associated with the symbol. This happens with rare symbols such
  // as __restore in glibc.  Otherwise, check and see if the symbol is
  // long enough to include "pos".
  //
  // Note that the assumption might produce wrong symbol names in very
  // rare cases.  Suppose the last symbol in the symbol map has no
  // size information and the program counter is pointing to an
  // address after the start address of the symbol?  If necessary we
  // might want to add sanity checks, such as not believing that a
  // procedure without size information is more than a few hundred
  // kilobytes in size.
  auto get_addr = [this](size_t i) {
    return (symbol_map_compression_level_ == 0) ? symbols_[i].addr : GetAddr(i);
  };
  const uint64_t sym_addr = get_addr(index);
  const uint64_t sym_size = (symbol_map_compression_level_ == 0)
                                ? symbols_[index].size
                                : GetSizeWithAddr(index, sym_addr);
  if ((sym_size == 0) || (pos >= sym_addr && pos - sym_addr < sym_size)) {
    // Multiple symbols may have the same address. We prefer the
    // lexicographically greatest name. (We assume all symbols with the same
    // start also have the same size, since otherwise would imply an ODR
    // violation.)
    if (name) {
      // Returns nullptr for names that can't be read; see CanReadString().
      auto get_name = [this](size_t i) -> const char* {
        const char* const sym_name = (symbol_map_compression_level_ == 0)
                                         ? symbols_[i].name
                                         : GetName(i);
        return (copy_symbol_names_ || CanReadString(sym_name)) ? sym_name
                                                               : nullptr;
      };
      const char* best_name = get_name(index);
      size_t eq_index = index;
      while (eq_index != 0) {
        --eq_index;
        if (get_addr(eq_index) != sym_addr) {
          break;
        }
        const char* prev_name = get_name(eq_index);
        if (prev_name != nullptr &&
            (best_name == nullptr || strcmp(prev_name, best_name) > 0)) {
          best_name = prev_name;
        }
      }
      if (best_name == nullptr) return false;
      *name = best_name;
    }
    if (start) *start = sym_addr;
    if (size) *size = sym_size;

    return true;
  }
  return false;
}

const char* SymbolMap::GetSymbolAtPosition(uint64_t pos) const {
  const char* name = nullptr;
  if (GetSymbolInfoAtPosition(pos, &name, nullptr, nullptr))
    return name;
  else
    return nullptr;
}

std::string SymbolMap::GetDemangledSymbolAtPosition(uint64_t pos) const {
  std::string demangled;
  GetDemangledSymbolAtPositionToString(pos, &demangled);
  return demangled;
}

void SymbolMap::GetDemangledSymbolAtPositionToString(uint64_t pos,
                                                     std::string* out) const {
  const char* name = GetSymbolAtPosition(pos);
  if (name == nullptr) return;
  util::DemangleToString(name, out);
}

SymbolMap::Iterator* SymbolMap::GetIterator() const {
  EnsureFinalized();
  if (symbol_map_compression_level_ == 0) {
    return new Iterator(symbols_.begin(), symbols_.end());
  } else {
    return new Iterator(this, 0, name_shrunk_array_.size());
  }
}

SymbolMap::Iterator* SymbolMap::GetIteratorFrom(uint64_t pos) const {
  EnsureFinalized();
  if (symbol_map_compression_level_ == 0) {
    auto it =
        std::lower_bound(symbols_.begin(), symbols_.end(), pos, SymbolCmp());
    return new Iterator(it, symbols_.end());
  } else {
    const size_t index = LowerBoundAddr(pos);
    return new Iterator(this, index, addr_shrunk_array_.size());
  }
}

void SymbolMap::EnsureFinalized() const {
  absl::call_once(once_, &SymbolMap::Finalize, const_cast<SymbolMap*>(this));
}

// At level 1, ShrunkArray::Write stores every value at the bit width of the
// largest one (and builds no frequency table), so the address column costs
// n * bit_width(largest token) bits, plus 64 bits per addr_overflow_ entry.
// This picks the cheapest power-of-two cap from a histogram of the bit widths
// of the in-block offsets. Tokens are 32-bit, so the cap is at most 2^31; if
// every offset is below that, keeping them all inline is one of the choices.
uint64_t SymbolMap::Level1AddrInlierCap(absl::Span<const Symbol> symbols) {
  // count[w] and max_offset[w] describe the offsets of bit width w.
  uint64_t count[65] = {};
  uint64_t max_offset[65] = {};
  for (size_t begin = 0; begin < symbols.size(); begin += kAddrBlockSize) {
    const size_t end = std::min(begin + kAddrBlockSize, symbols.size());
    for (size_t i = begin; i < end; ++i) {
      const uint64_t offset = symbols[i].addr - symbols[begin].addr;
      const int width = std::bit_width(offset);
      ++count[width];
      max_offset[width] = std::max(max_offset[width], offset);
    }
  }
  // Cap 2^k keeps the offsets of bit width <= k inline. The overflow tokens
  // follow the largest inline offset.
  const uint64_t n = symbols.size();
  uint64_t overflows = n;
  uint64_t max_inlier = 0;
  uint64_t best_cap = 1;
  uint64_t best_bits = std::numeric_limits<uint64_t>::max();
  for (int k = 0; k <= 31; ++k) {
    overflows -= count[k];
    max_inlier = std::max(max_inlier, max_offset[k]);
    const uint64_t bits =
        n * std::bit_width(max_inlier + overflows) + 64 * overflows;
    if (bits < best_bits) {
      best_bits = bits;
      best_cap = 1ULL << k;
    }
  }
  return best_cap;
}

void SymbolMap::Finalize() {
  CHECK(!finalized_);
  // names_ are not needed anymore.
  NameHashSet().swap(names_);  // Also free storage

  std::sort(symbols_.begin(), symbols_.end(),
            [](Symbol const& a, Symbol const& b) { return a.addr < b.addr; });

  if (symbol_map_compression_level_ == 0) {
    // Free any excess storage used by exponential resizing as the symbols_
    // vector was being built.
    symbols_.shrink_to_fit();
  } else {
    VLOG(1) << "Symbol table compression started";
    const size_t n = symbols_.size();
    // Address offsets at or above addr_inlier_cap go to addr_overflow_. At
    // level 1 the cap is the cheapest one for this map (see
    // Level1AddrInlierCap()). At levels 2-3 the cap is the largest power of
    // two <= n, clamped to [2^16, 2^20]: ShrunkArray::Write may count value
    // frequencies in a dense table of 8 bytes per possible value, and tying
    // the cap to n keeps that table within a small multiple of the column
    // buffers, so mid-sized tables do not get a higher build peak than the
    // plain encoding.
    uint64_t addr_inlier_cap = 1ULL << 16;
    if (symbol_map_compression_level_ == 1) {
      addr_inlier_cap = Level1AddrInlierCap(symbols_);
    } else {
      while (addr_inlier_cap < (1ULL << 20) && 2 * addr_inlier_cap <= n) {
        addr_inlier_cap *= 2;
      }
    }

    // All three columns are encoded into temporary buffers first, and
    // symbols_ is released before any ShrunkArray is built, so the
    // ShrunkArray::Write temporaries never coexist with symbols_.

    // 1. Encode symbol sizes as ZigZag residuals relative to the adjacent
    // symbol address span (symbols_[i + 1].addr - symbols_[i].addr) when that
    // span is in (0, kMaxPredictedSizeSpan].
    auto encode_size = [&](size_t i) -> uint64_t {
      if (i + 1 < n) {
        const uint64_t span = symbols_[i + 1].addr - symbols_[i].addr;
        if (span > 0 && span <= kMaxPredictedSizeSpan) {
          return ZigZagEncode64(static_cast<int64_t>(span - symbols_[i].size));
        }
      }
      return symbols_[i].size;
    };
    std::vector<uint32_t> size_buf(n);
    std::vector<uint64_t> size_buf64;
    for (size_t i = 0; i < n; ++i) {
      const uint64_t enc_size = encode_size(i);
      if (ABSL_PREDICT_FALSE(enc_size > std::numeric_limits<uint32_t>::max())) {
        // Rare: store the whole column as 64-bit values instead.
        std::vector<uint32_t>().swap(size_buf);
        size_buf64.resize(n);
        for (size_t j = 0; j < n; ++j) {
          size_buf64[j] = encode_size(j);
        }
        break;
      }
      size_buf[i] = static_cast<uint32_t>(enc_size);
    }

    // 2. Encode sorted symbol start addresses as offsets from the first
    // address of their block of kAddrBlockSize symbols, placing overflow
    // tokens right above the largest inlier offset.
    std::vector<uint32_t> addr_buf(n);
    std::vector<uint32_t> overflow_pos;
    const size_t num_addr_blocks = (n + kAddrBlockSize - 1) / kAddrBlockSize;
    addr_block_bases_.resize(num_addr_blocks);
    uint32_t max_addr_inlier = 0;
    for (size_t b = 0; b < num_addr_blocks; ++b) {
      const size_t start_idx = b * kAddrBlockSize;
      const size_t end_idx = std::min(start_idx + kAddrBlockSize, n);
      const uint64_t base = symbols_[start_idx].addr;
      addr_block_bases_[b] = base;
      for (size_t i = start_idx; i < end_idx; ++i) {
        const uint64_t offset = symbols_[i].addr - base;
        if (ABSL_PREDICT_FALSE(offset >= addr_inlier_cap)) {
          overflow_pos.push_back(static_cast<uint32_t>(i));
          addr_overflow_.push_back(symbols_[i].addr);
        } else {
          const uint32_t off32 = static_cast<uint32_t>(offset);
          addr_buf[i] = off32;
          max_addr_inlier = std::max(max_addr_inlier, off32);
        }
      }
    }
    addr_overflow_threshold_ = static_cast<uint64_t>(max_addr_inlier) + 1;
    uint32_t overflow_token = static_cast<uint32_t>(addr_overflow_threshold_);
    for (uint32_t pos : overflow_pos) {
      addr_buf[pos] = overflow_token++;
    }
    std::vector<uint32_t>().swap(overflow_pos);
    addr_overflow_.shrink_to_fit();

    // 3. Name pointers keep the global-bias encoding (CompressedUintArray
    // subtracts the smallest pointer).
    std::vector<uint64_t> name_buf(n);
    for (size_t i = 0; i < n; ++i) {
      name_buf[i] = reinterpret_cast<uint64_t>(symbols_[i].name);
    }

    // symbols_ is no longer needed: release it before building the shrunk
    // arrays, and release each buffer as soon as its array is built.
    std::vector<Symbol>().swap(symbols_);
    if (ABSL_PREDICT_FALSE(!size_buf64.empty())) {
      size_shrunk_array_.Assign(absl::MakeSpan(size_buf64),
                                symbol_map_compression_level_);
      std::vector<uint64_t>().swap(size_buf64);
    } else {
      size_shrunk_array_.Assign(absl::MakeSpan(size_buf),
                                symbol_map_compression_level_);
      std::vector<uint32_t>().swap(size_buf);
    }
    addr_shrunk_array_.Assign(absl::MakeSpan(addr_buf),
                              symbol_map_compression_level_);
    std::vector<uint32_t>().swap(addr_buf);
    name_shrunk_array_.Assign(absl::MakeSpan(name_buf),
                              symbol_map_compression_level_);

    VLOG(1) << "Symbol table compression finished. name_shrunk_array_ "
            << name_shrunk_array_.shrunk_array_byte_length()
            << ", addr_shrunk_array_ "
            << addr_shrunk_array_.shrunk_array_byte_length()
            << ", size_shrunk_array_ "
            << size_shrunk_array_.shrunk_array_byte_length() << ", total size "
            << name_shrunk_array_.shrunk_array_byte_length() +
                   addr_shrunk_array_.shrunk_array_byte_length() +
                   size_shrunk_array_.shrunk_array_byte_length() +
                   addr_block_bases_.capacity() * sizeof(addr_block_bases_[0]) +
                   addr_overflow_.capacity() * sizeof(addr_overflow_[0])
            << " versus " << n * sizeof(Symbol);
  }

  finalized_ = true;
}

#if __ELF__

// Callback for dl_iterate_phdr. Used to identify the main binary, by
// exploiting the fact that dl_iterate_phdr calls the callback for the main
// program first, and then each dynamic library in turn (except not here, we
// return 1 to abort iteration on the first call).
static int GetMainExecutableBaseAddressCB(struct dl_phdr_info* info,
                                          size_t size, void* data) {
  uint64_t* out = static_cast<uint64_t*>(data);
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    if (info->dlpi_phdr[i].p_type == PT_LOAD) {
      *out = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
      return 1;
    }
  }
  // Failed to find a load address -- shouldn't happen, but we still don't
  // want keep iterating through dynamic libraries, so we still return 1.
  return 1;
}

// Returns the base address of the main program.
static uint64_t GetMainExecutableBaseAddress() {
  uint64_t ret = 0;
#if !defined(__ANDROID_API__) || !defined(__arm__) || __ANDROID_API__ >= 21
  // <path> only
  // declares dl_iterate_phdr for __arm__ when __ANDROID_API__ is >= 21.
  dl_iterate_phdr(GetMainExecutableBaseAddressCB, &ret);
#endif
  return ret;
}

#endif  // __ELF__

bool SymbolMap::PopulateSymbols(
    SymbolMap& symbols, absl::Span<const uint64_t> filter_addrs,
    size_t min_mappings, std::vector<internal::AddressRange>* loaded_ranges,
    std::vector<internal::AddressRange>* unsymbolizable_ranges) {
  // For non-ELF platforms, we currently have no mechanism to enumerate our own
  // symbols. In this case we just leave the map empty, and all operations will
  // fail to resolve anything useful.
#ifdef ABSL_HAVE_VDSO_SUPPORT
  bool load_vdso = filter_addrs.empty();
#endif
#if __ELF__
  struct Info {
    std::string file_name;
    uint64_t file_offset = 0;
    uint64_t mem_offset = 0;
    uint64_t length = 0;
  };
  auto info_lt = [](const Info& a, const Info& b) {
    return std::tie(a.file_name, a.file_offset, a.mem_offset, a.length) <
           std::tie(b.file_name, b.file_offset, b.mem_offset, b.length);
  };
  auto matches_filter = [filter_addrs](uint64_t start, uint64_t end) {
    if (filter_addrs.empty()) return true;
    if (end <= filter_addrs.front() || filter_addrs.back() < start) {
      return false;
    }
    const auto it = absl::c_lower_bound(filter_addrs, start);
    return it != filter_addrs.end() && *it < end;
  };

  ProcMapsIterator it(0);  // 0 -> current process.

  // When copy_symbol_names_ == true, ElfReader will create new /proc/.../maps
  // mappings. We don't want these mappings to interfere with ProcMapsIterator,
  // so we first accumulate iteration results into image_info, and then process
  // all images without any further ProcMapsIterator involvement.
  std::vector<Info> image_info;
  std::optional<internal::AddressRange> vdso_range;
  if (it.Valid()) {
    // When filtering, store all named r-xp mappings in compact flat storage
    // during the single /proc/self/maps pass so we can count total mappings
    // and retain every r-xp VMA of each matched file without per-line
    // std::string allocations for unmatched DSOs.
    struct RawMapping {
      size_t name_offset = 0;
      size_t name_length = 0;
      uint64_t file_offset = 0;
      uint64_t mem_offset = 0;
      uint64_t length = 0;
    };
    std::string raw_names;
    std::vector<RawMapping> raw_mappings;
    absl::flat_hash_set<std::string> matched_files;
    size_t num_executable_mappings = 0;

    auto is_tagged_anon = [](absl::string_view name) {
      // This is an anonymous VMA that has been tagged using
      // prctl(PR_SET_VMA).
      static constexpr absl::string_view kAnonTag = "[anon:";
      return absl::StartsWith(name, kAnonTag);
    };
    uint64_t mem_offset = 0;
    uint64_t end = 0;
    uint64_t file_offset = 0;
    char* file_name = nullptr;
    char* flags = nullptr;
    std::string memfd_name;
    while (
        it.Next(&mem_offset, &end, &flags, &file_offset, nullptr, &file_name)) {
      VLOG(10) << "[" << std::hex << mem_offset << ", " << std::hex << end
               << "] file offset: " << std::hex << file_offset
               << " flags: " << flags << " name: '" << file_name << "'";
      // We only collect "r-xp" maps (i.e. readonly and executable).
      // We don't collect writable maps.  They are most likely for data.
      if (flags[0] != 'r' || flags[1] != '-' || flags[2] != 'x') {
        if (unsymbolizable_ranges != nullptr &&
            matches_filter(mem_offset, end)) {
          unsymbolizable_ranges->push_back(
              internal::AddressRange{.start = mem_offset, .end = end});
        }
        continue;
      }

      if (file_name != nullptr && absl::string_view(file_name) == "[vdso]") {
        if (matches_filter(mem_offset, end)) {
#ifdef ABSL_HAVE_VDSO_SUPPORT
          load_vdso = true;
#endif
          vdso_range = internal::AddressRange{.start = mem_offset, .end = end};
        }
        continue;
      }

      static constexpr absl::string_view kMemfdTag = "/memfd:google_dlopen_";
      if (&dlopen_with_offset::GetDlFdPath != nullptr && file_name != nullptr &&
          absl::StartsWith(file_name, kMemfdTag)) {
        if (auto fd_path = dlopen_with_offset::GetDlFdPath(file_name);
            fd_path.ok()) {
          memfd_name = *std::move(fd_path);
          file_name = memfd_name.data();
        }
      }
      if (file_offset == 0 && (file_name == nullptr || file_name[0] == '\0' ||
                               is_tagged_anon(file_name) ||
                               absl::StrContains(file_name, " (deleted)"))) {
        // Special case: file text may have been remapped to hugepages.
        // b/28220908. Only do that when iterating over our own map.
        absl::debugging_internal::GetFileMappingHint(
            reinterpret_cast<const void**>(&mem_offset),
            reinterpret_cast<const void**>(&end), &file_offset,
            const_cast<const char**>(&file_name));
      }
      if (file_name == nullptr || file_name[0] == '\0' ||
          is_tagged_anon(file_name)) {
        if (unsymbolizable_ranges != nullptr &&
            matches_filter(mem_offset, end)) {
          unsymbolizable_ranges->push_back(
              internal::AddressRange{.start = mem_offset, .end = end});
        }
        continue;
      }

      ++num_executable_mappings;
      const uint64_t length = end - mem_offset;
      if (filter_addrs.empty()) {
        image_info.push_back(Info{
            .file_name = file_name,
            .file_offset = file_offset,
            .mem_offset = mem_offset,
            .length = length,
        });
      } else {
        const absl::string_view name_view(file_name);
        if (matches_filter(mem_offset, end)) {
          matched_files.emplace(name_view);
        }
        const size_t name_offset = raw_names.size();
        raw_names.append(name_view.data(), name_view.size());
        raw_mappings.push_back(RawMapping{
            .name_offset = name_offset,
            .name_length = name_view.size(),
            .file_offset = file_offset,
            .mem_offset = mem_offset,
            .length = length,
        });
      }
    }

    if (num_executable_mappings < min_mappings) {
      return false;
    }

    if (!filter_addrs.empty() && !matched_files.empty()) {
      for (const RawMapping& mapping : raw_mappings) {
        const absl::string_view name_view = absl::string_view(raw_names).substr(
            mapping.name_offset, mapping.name_length);
        if (matched_files.contains(name_view)) {
          image_info.push_back(Info{
              .file_name = std::string(name_view),
              .file_offset = mapping.file_offset,
              .mem_offset = mapping.mem_offset,
              .length = mapping.length,
          });
        }
      }
    }

    // With --mlock_style=all, we may have duplicates in the image_info.
    // b/196670643. Filter them out.
    absl::c_sort(image_info, info_lt);
    const Info* prev = nullptr;
    absl::flat_hash_set<std::pair<absl::string_view, uint64_t>>
        loaded_offset_zero_images;

    const uint64_t main_base =
        filter_addrs.empty() ? GetMainExecutableBaseAddress() : 0;
    std::vector<internal::AddressRange> pending_file_ranges;
    bool current_file_loaded = false;
    auto flush_file_ranges = [&] {
      auto* const dest =
          current_file_loaded ? loaded_ranges : unsymbolizable_ranges;
      if (dest != nullptr) {
        dest->insert(dest->end(), pending_file_ranges.begin(),
                     pending_file_ranges.end());
      }
      pending_file_ranges.clear();
      current_file_loaded = false;
    };
    for (const Info& info : image_info) {
      if (prev != nullptr && !info_lt(info, *prev) && !info_lt(*prev, info)) {
        VLOG(5) << "Discarding duplicate entry for " << info.file_name;
        continue;
      }
      if (prev != nullptr && prev->file_name != info.file_name) {
        flush_file_ranges();
      }
      prev = &info;
      if (loaded_ranges != nullptr || unsymbolizable_ranges != nullptr) {
        pending_file_ranges.push_back(internal::AddressRange{
            .start = info.mem_offset,
            .end = info.mem_offset + info.length,
        });
      }

      const uint64_t elf_offset = 0;
      // ElfReader::AddSymbols() parses the entire ELF image regardless of
      // `info.length`, so deduplicate offset-0 reads for the same mapped image
      // (keyed by path and ELF load base) to avoid duplicate symbols when a
      // file has multiple executable VMAs (e.g. hugepage_text or -z
      // separate-code).
      if (elf_offset == 0 &&
          !loaded_offset_zero_images
               .emplace(info.file_name, info.mem_offset - info.file_offset)
               .second) {
        continue;
      }
      ElfReader reader(info.file_name, elf_offset, !symbols.copy_symbol_names_);
      if (reader.IsElf32File() || reader.IsElf64File()) {
        current_file_loaded = true;
        // TODO: ask the ELF reader in advance how many symbols there
        // will be, so we can avoid the need for repeated reallocations.
        reader.AddSymbols(&symbols, info.mem_offset, info.file_offset,
                          info.length);
        // If this is the main binary, check if is stripped.
        if (filter_addrs.empty() && info.mem_offset == main_base) {
          symbols.stripped_ = !reader.HasSymbolNames();
        }
      }
    }
    flush_file_ranges();
  } else if (min_mappings != 0) {
    return false;
  }

  if (g_genlibs != nullptr) {
    for (const GeneratedLibrary& lib : *g_genlibs) {
      if (!matches_filter(lib.map_beg, lib.map_end)) continue;
      ElfReader reader(lib.elf_name, 0, !symbols.copy_symbol_names_);
      if (reader.IsNativeElfFile()) {
        if (loaded_ranges != nullptr) {
          loaded_ranges->push_back(
              internal::AddressRange{.start = lib.map_beg, .end = lib.map_end});
        }
        const uint64_t length = lib.map_end - lib.map_beg;
        reader.AddSymbols(&symbols, lib.map_beg, lib.map_offset, length);
      } else if (unsymbolizable_ranges != nullptr) {
        unsymbolizable_ranges->push_back(
            internal::AddressRange{.start = lib.map_beg, .end = lib.map_end});
      }
    }
  }
#endif  // __ELF__

#if __ELF__
  bool vdso_loaded = false;
#endif
#ifdef ABSL_HAVE_VDSO_SUPPORT  // defined in vdso_support.h
  if (load_vdso) {
    absl::debugging_internal::VDSOSupport vdso;
    if (vdso.IsPresent()) {
#if __ELF__
      vdso_loaded = true;
#endif
      absl::debugging_internal::VDSOSupport::SymbolIterator it = vdso.begin();
      for (; it != vdso.end(); ++it) {
        const absl::debugging_internal::VDSOSupport::SymbolInfo& info = *it;
        int symbol_type = (sizeof(info.address) == 4)
                              ? ELF32_ST_TYPE(info.symbol->st_info)
                              : ELF64_ST_TYPE(info.symbol->st_info);
        // Add only STT_FUNC symbols. Ignore OBJECT, SECTION, etc.
        if (symbol_type == STT_FUNC) {
          symbols.AddSymbol(info.name,
                            reinterpret_cast<uintptr_t>(info.address),
                            info.symbol->st_size);
        }
      }
    }
  }
#endif  // ABSL_HAVE_VDSO_SUPPORT
#if __ELF__
  if (vdso_range.has_value()) {
    auto* const dest = vdso_loaded ? loaded_ranges : unsymbolizable_ranges;
    if (dest != nullptr) {
      dest->push_back(*vdso_range);
    }
  }
#endif  // __ELF__
  symbols.EnsureFinalized();
  return true;
}

SymbolMapIterator::~SymbolMapIterator() = default;

namespace {

// Finds the position x at which p(x) first returns true.
// [f, f + length) is a partitioned range where there is at most one offset m
// in [1, length) such that p(f + m - 1) == false and p(f + m) == true.
// Note that [a, b) is a semi-open range, where b is not included.
template <typename Pred>
size_t partition_point_n(size_t f, size_t length, Pred p) {
  while (length != 0) {
    const size_t half_length = length / 2;
    const size_t i_middle = f + half_length;
    if (p(i_middle)) {
      // i_middle is >= the partition_point.
      length = half_length;
    } else {
      // i_middle is < the partition point.
      length -= (half_length + 1);
      f = i_middle + 1;
    }
  }
  return f;
}

}  // namespace

template <typename IntegerType>
void SymbolMap::CompressedUintArray::AssignImpl(absl::Span<IntegerType> value,
                                                int compression_level) {
  DCHECK_GT(compression_level, 0);
  DCHECK_LE(compression_level, 3);
  number_of_items_ = value.size();
  const IntegerType minimum_value =
      value.empty() ? 0 : *std::min_element(value.begin(), value.end());
  for (IntegerType& v : value) {
    v -= minimum_value;
  }
  ShrunkArray::Write(value.data(), number_of_items_, compression_level,
                     decode_key_, &shrunk_array_);
  shrunk_array_.shrink_to_fit();
  reader_ = Bind();
  bias_ = minimum_value;
}

void SymbolMap::CompressedUintArray::Assign(absl::Span<uint64_t> value,
                                            int compression_level) {
  AssignImpl(value, compression_level);
}

void SymbolMap::CompressedUintArray::Assign(absl::Span<uint32_t> value,
                                            int compression_level) {
  AssignImpl(value, compression_level);
}

size_t SymbolMap::CompressedUintArray::shrunk_array_byte_length() const {
  return shrunk_array_.capacity() * sizeof(uint64_t);
}

uint64_t SymbolMap::CompressedUintArray::Get(size_t index) const {
  DCHECK_LT(index, size());
  return bias_ + reader_->SharedGet(index);
}

std::unique_ptr<ShrunkArray::Reader> SymbolMap::CompressedUintArray::Bind()
    const {
  auto reader = absl::WrapUnique(ShrunkArray::Reader::New());
  reader->Bind(shrunk_array_.data(), decode_key_);
  return reader;
}

// Returns the first symbol index in [0, n) for which `pred(addr)` is true, or
// `n` if none (`pred` must be false before true across sorted addresses).
template <typename Pred>
size_t SymbolMap::PartitionPointAddr(Pred pred) const {
  const size_t block_idx = partition_point_n(
      0, addr_block_bases_.size(),
      [this, &pred](size_t b) { return pred(addr_block_bases_[b]); });
  if (block_idx == 0) {
    return 0;
  }
  const size_t begin = (block_idx - 1) * kAddrBlockSize + 1;
  const size_t end =
      std::min(block_idx * kAddrBlockSize, addr_shrunk_array_.size());
  return partition_point_n(begin, end - begin, [this, &pred](size_t index) {
    return pred(GetAddr(index));
  });
}

size_t SymbolMap::UpperBoundAddr(uint64_t pos) const {
  return PartitionPointAddr([pos](uint64_t addr) { return pos < addr; });
}

size_t SymbolMap::LowerBoundAddr(uint64_t pos) const {
  return PartitionPointAddr([pos](uint64_t addr) { return pos <= addr; });
}

}  // namespace util
