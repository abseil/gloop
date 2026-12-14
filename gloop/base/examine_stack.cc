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

#include "gloop/base/examine_stack.h"

#include <inttypes.h>  // PRIxPTR
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <sys/mman.h>
#include <ucontext.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <ostream>
#include <string>
#include <type_traits>

// You're not allowed to use anything outside of base/ here (otherwise
// the library you use might as well be part of base!).  So, no strutil
// or other handy things -- you get to do that sort of thing "by hand".

#include "absl/base/attributes.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/optimization.h"
#include "absl/debugging/internal/examine_stack.h"
#include "absl/debugging/internal/symbolize.h"
#include "absl/debugging/stacktrace.h"
#include "absl/debugging/symbolize.h"
#include "absl/flags/flag.h"
#include "absl/functional/function_ref.h"
#include "absl/log/internal/globals.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gloop/base/proc_maps.h"

#ifdef __linux__
#include "gloop/base/signal-handler.h"
#endif

namespace {
ABSL_CONST_INIT std::atomic<bool> g_symbolize_stacktrace{true};
constexpr int kDefaultDumpStackFramesLimit = 128;
}  // namespace

ABSL_FLAG(bool, dump_all_maps_on_failure, false,
          "Include all mappings (rather than just code files) from"
          "/proc/self/maps in a failure dump");

ABSL_FLAG(bool, symbolize_stacktrace, true,
          "Symbolize the stack trace in the tombstone (and any stack trace "
          "dumped with various Dump*StackTrace() functions)")
    .OnUpdate([] {
      g_symbolize_stacktrace.store(absl::GetFlag(FLAGS_symbolize_stacktrace),
                                   std::memory_order_relaxed);
      absl::log_internal::EnableSymbolizeLogStackTrace(
          absl::GetFlag(FLAGS_symbolize_stacktrace));
    });

ABSL_FLAG(bool, skip_address_map, false,
          "Skip the address map in the tombstone");

ABSL_FLAG(
    int, dump_stack_frames_limit, kDefaultDumpStackFramesLimit,
    "Maximum number of stack frames to print. "
    "Caution: increasing the default may cause timeout during stack printing. "
    "You may need to adjust --stacktrace_timeout and/or set "
    "--alarm_on_failure=no.")
    .OnUpdate([] {
      absl::log_internal::SetMaxFramesInLogStackTrace(
          absl::GetFlag(FLAGS_dump_stack_frames_limit));
    });

namespace base {

// Async signal-safe - usable in signal handlers.
void DebugWriteToStderr(const char* data, void* unused) {
  absl::raw_log_internal::AsyncSignalSafeWriteError(data, strlen(data));
}

void DebugWriteToStream(const char* data, void* os) {
  auto* cast_os = static_cast<std::ostream*>(os);
  *cast_os << data;
}

void DebugWriteToFile(const char* data, void* file) {
  fwrite(data, strlen(data), 1, reinterpret_cast<FILE*>(file));
}

void DebugWriteToString(const char* data, void* str) {
  reinterpret_cast<std::string*>(str)->append(data);
}

// Returns the stack pointer from signal context, nullptr if unknown.
// vuc is a ucontext_t *.  We use void* to avoid the use
// of ucontext_t on non-POSIX systems.
uintptr_t GetSP(void* const vuc) {
#ifdef __linux__
  if (vuc != nullptr) {
    ucontext_t* context = reinterpret_cast<ucontext_t*>(vuc);
#if defined(__aarch64__)
    return context->uc_mcontext.sp;
#elif defined(__arm__)
    return context->uc_mcontext.arm_sp;
#elif defined(__i386__)
    static_assert(7 < std::extent_v<decltype(context->uc_mcontext.gregs)>,
                  "gregs_array_too_small");
    return context->uc_mcontext.gregs[REG_ESP];
#elif defined(__powerpc64__)
    return context->uc_mcontext.gp_regs[1];
#elif defined(__powerpc__)
    return context->uc_mcontext.regs->gpr[1];
#elif defined(__x86_64__)
    static_assert(15 < std::extent_v<decltype(context->uc_mcontext.gregs)>,
                  "gregs_array_too_small");
    return context->uc_mcontext.gregs[REG_RSP];
#elif defined(__riscv)
    return context->uc_mcontext.__gregs[REG_SP];
#else
#error "Undefined Architecture."
#endif
  }
#elif defined(__akaros__)
  auto* ctx = reinterpret_cast<struct user_context*>(vuc);
  return get_user_ctx_sp(ctx);
#endif
  return 0;
}

#if defined(__linux__)
static const char* kNoPrint = nullptr;

#if defined(__i386__)
// If i is a valid register number, store its name in *name and its value
// (extraced from *vuc) in *value and return true. Else return false.
//
// Can store special value kNoPrint in *name if register should not be printed.
//
static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  // EIP is printed in the stack trace, so skip it, so we fit in three lines.
  static const std::array<const char*, 19> reg_names = {
      " gs", " fs", " es", " ds", "edi",    "esi", "ebp", "esp", "ebx", "edx",
      "ecx", "eax", "trp", "err", kNoPrint, " cs", "efl", "usp", " ss"};
  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  static_assert(std::extent_v<decltype(uc->uc_mcontext.gregs)> ==
                reg_names.size());
  if (static_cast<size_t>(i) < reg_names.size()) {
    *value = uc->uc_mcontext.gregs[i];
    *name = reg_names[i];
    return true;
  }
  return false;
}

#elif defined(__x86_64__)
static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  (void)kNoPrint;  // unused

  static const std::array<const char* const, 23> reg_names = {
      " r8", " r9", "r10", "r11", "r12", "r13", "r14", "r15",
      "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx", "rsp",
      "rip", "efl", "cgf", "err", "trp", "msk", "cr2"};
  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  static_assert(std::extent_v<decltype(uc->uc_mcontext.gregs)> ==
                reg_names.size());

  if (static_cast<size_t>(i) < reg_names.size()) {
    *value = uc->uc_mcontext.gregs[i];
    *name = reg_names[i];
    return true;
  }
  return false;
}

#elif defined(__powerpc__)
// This includes 32-bit and 64-bit PowerPC
static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  (void)kNoPrint;  // unused

  static const std::array<const char*, 44> reg_names = {
      " r0", " r1", " r2", " r3", " r4",  " r5", " r6",   " r7",     " r8",
      " r9", "r10", "r11", "r12", "r13",  "r14", "r15",   "r16",     "r17",
      "r18", "r19", "r20", "r21", "r22",  "r23", "r24",   "r25",     "r26",
      "r27", "r28", "r29", "r30", "r31",  "nip", "msr",   "orig_r3", "ctr",
      " lr", "xer", "ccr", " mq", "trap", "dar", "dsisr", "result"};

// struct mcontext have different field names for 32-bit and 64-bit PowerPC.
#ifdef __powerpc64__
#define PPC_GREGS gp_regs
#else
#define PPC_GREGS regs->gpr
#endif
  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  constexpr size_t kNumGregs =
      std::extent_v<decltype(uc->uc_mcontext.PPC_GREGS)>;
  static_assert(reg_names.size() == 12 + kNumGregs);
  if (static_cast<size_t>(i) < reg_names.size()) {
    *name = reg_names[i];
    switch (i) {
      case kNumGregs:
        *value = uc->uc_mcontext.regs->nip;
        break;
      case kNumGregs + 1:
        *value = uc->uc_mcontext.regs->msr;
        break;
      case kNumGregs + 2:
        *value = uc->uc_mcontext.regs->orig_gpr3;
        break;
      case kNumGregs + 3:
        *value = uc->uc_mcontext.regs->ctr;
        break;
      case kNumGregs + 4:
        *value = uc->uc_mcontext.regs->link;
        break;
      case kNumGregs + 5:
        *value = uc->uc_mcontext.regs->xer;
        break;
      case kNumGregs + 6:
        *value = uc->uc_mcontext.regs->ccr;
        break;
      case kNumGregs + 7:
        *value = uc->uc_mcontext.regs->mq;
        break;
      case kNumGregs + 8:
        *value = uc->uc_mcontext.regs->trap;
        break;
      case kNumGregs + 9:
        *value = uc->uc_mcontext.regs->dar;
        break;
      case kNumGregs + 10:
        *value = uc->uc_mcontext.regs->dsisr;
        break;
      case kNumGregs + 11:
        *value = uc->uc_mcontext.regs->result;
        break;
      default:
        *value = uc->uc_mcontext.PPC_GREGS[i];
        break;
    }
    return true;
  }
  return false;
}
#elif defined(__aarch64__)
// Finds the ESR_EL1 value that the kernel saved in the esr_context record of
// the signal frame. Returns false if there is no such record, for example when
// the thread has never taken a fault. The kernel keeps the last fault's
// syndrome per thread, so for a signal not raised by a fault (e.g. SIGABRT)
// the record, if present, describes an earlier fault; consumers should
// interpret it together with the signal number and si_code, as with x86 `err`
// and `trp`.
//
// uc_mcontext.__reserved holds a sequence of 16-byte aligned records, each
// starting with a {magic, size} header, ending with a zero-size terminator (see
// the Linux UAPI header arch/arm64/include/uapi/asm/sigcontext.h). The
// esr_context layout is spelled out here because older kernel headers do not
// define it. The walk doesn't assume the records are well formed and never
// reads past the end of __reserved.
//
// Async-signal-safe.
static bool GetAarch64Esr(const ucontext_t* uc, uintptr_t* esr) {
  constexpr uint32_t kEsrMagic = 0x45535201;
  struct EsrContext {
    uint32_t magic;
    uint32_t size;
    uint64_t esr;
  };
  // Every record is a multiple of 16 bytes, so this is also the smallest one.
  constexpr size_t kRecordAlign = 16;
  static_assert(sizeof(EsrContext) == kRecordAlign);
  const char* const begin =
      reinterpret_cast<const char*>(uc->uc_mcontext.__reserved);
  const char* const end = begin + sizeof(uc->uc_mcontext.__reserved);

  for (const char* cur = begin;
       static_cast<size_t>(end - cur) >= sizeof(EsrContext);) {
    const auto* record = reinterpret_cast<const EsrContext*>(cur);
    // Stop at the terminator (size 0) or a malformed record.
    if (record->size == 0 || record->size % kRecordAlign != 0) break;
    if (record->magic == kEsrMagic) {
      *esr = record->esr;
      return true;
    }
    if (record->size > static_cast<size_t>(end - cur)) break;
    cur += record->size;
  }
  return false;
}

static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  static constexpr auto reg_names = std::to_array<const char*>({
      " x0", " x1", " x2", " x3", " x4", " x5", " x6",    " x7", " x8",
      " x9", "x10", "x11", "x12", "x13", "x14", "x15",    "x16", "x17",
      "x18", "x19", "x20", "x21", "x22", "x23", "x24",    "x25", "x26",
      "x27", "x28", "x29", "x30", "sp",  "pc",  "pstate", "esr",
  });
  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  constexpr int kNumMcontextRegs =
      std::extent_v<decltype(uc->uc_mcontext.regs)>;

  // For aarch64, we dump 4 additional special registers not
  // in uc_mcontext.regs. `esr` is skipped when the kernel did not save it.
  static_assert(kNumMcontextRegs + 4 == reg_names.size());

  if (static_cast<size_t>(i) < reg_names.size()) {
    *name = reg_names[i];
    switch (i) {
      case kNumMcontextRegs:
        *value = uc->uc_mcontext.sp;
        break;
      case kNumMcontextRegs + 1:
        *value = uc->uc_mcontext.pc;
        break;
      case kNumMcontextRegs + 2:
        *value = uc->uc_mcontext.pstate;
        break;
      case kNumMcontextRegs + 3:
        if (!GetAarch64Esr(uc, value)) *name = kNoPrint;
        break;
      default:
        *value = uc->uc_mcontext.regs[i];
    }
    return true;
  }
  return false;
}
#elif defined(__arm__)
static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  (void)kNoPrint;  // unused.
  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  switch (i) {
    case 0:
      *name = " r0";
      *value = uc->uc_mcontext.arm_r0;
      return true;
    case 1:
      *name = " r1";
      *value = uc->uc_mcontext.arm_r1;
      return true;
    case 2:
      *name = " r2";
      *value = uc->uc_mcontext.arm_r2;
      return true;
    case 3:
      *name = " r3";
      *value = uc->uc_mcontext.arm_r3;
      return true;
    case 4:
      *name = " r4";
      *value = uc->uc_mcontext.arm_r4;
      return true;
    case 5:
      *name = " r5";
      *value = uc->uc_mcontext.arm_r5;
      return true;
    case 6:
      *name = " r6";
      *value = uc->uc_mcontext.arm_r6;
      return true;
    case 7:
      *name = " r7";
      *value = uc->uc_mcontext.arm_r7;
      return true;
    case 8:
      *name = " r8";
      *value = uc->uc_mcontext.arm_r8;
      return true;
    case 9:
      *name = " r9";
      *value = uc->uc_mcontext.arm_r9;
      return true;
    case 10:
      *name = "r10";
      *value = uc->uc_mcontext.arm_r10;
      return true;
    case 11:
      *name = " fp";
      *value = uc->uc_mcontext.arm_fp;
      return true;
    case 12:
      *name = " ip";
      *value = uc->uc_mcontext.arm_ip;
      return true;
    case 13:
      *name = " sp";
      *value = uc->uc_mcontext.arm_sp;
      return true;
    case 14:
      *name = " lr";
      *value = uc->uc_mcontext.arm_lr;
      return true;
    case 15:
      *name = " pc";
      *value = uc->uc_mcontext.arm_pc;
      return true;
    default:
      return false;
  }
}
#elif defined(__riscv)
static bool GetRegister(int i, void* const vuc, uintptr_t* value,
                        const char** name) {
  (void)kNoPrint;  // unused

  ucontext_t* uc = reinterpret_cast<ucontext_t*>(vuc);
  static const std::array<const char*, 32> reg_names = {
      "pc",
      "ra",
      "sp",
      "gp",
      "tp",
      "t0",
      "t1",
      "t2",
      "s0",
      "s1",
      "a0",
      "a1",
      "a2",
      "a3",
      "a4",
      "a5",
      "a6",
      "a7",
      "s2",
      "s3",
      "s4",
      "s5",
      "s6",
      "s7",
      "s8",
      "s9",
      "s"
      "10",
      "s"
      "11",
      "t3",
      "t4",
      "t5",
      "t6",
  };
  static_assert(std::extent_v<decltype(uc->uc_mcontext.__gregs)> ==
                reg_names.size());
  if (static_cast<size_t>(i) < reg_names.size()) {
    *value = uc->uc_mcontext.__gregs[i];
    *name = reg_names[i];
    return true;
  }
  return false;
}
#else
// Generic no-op Implementation
static bool GetRegister(int i, uintptr_t* value, const char** name) {
  (void)kNoPrint;  // unused.
  return false;
}
#endif
#endif  // __linux__

// Dump the register context as directed by writer.
// vuc is a ucontext_t *.  We use void* to avoid the use
// of ucontext_t on non-POSIX systems.
void DumpRegisterContext(void* const vuc, DebugWriter* writer,
                         void* writer_arg) {
#if defined(__linux__)
  if (vuc != nullptr) {
    writer("--- CPU registers: ---\n", writer_arg);

    // Print multiple registers on the same line for conciseness.
    char line[250] = " ";
    size_t line_len = 1;
    uintptr_t value;
    const char* name;
    for (int reg = 0; GetRegister(reg, vuc, &value, &name); reg++) {
      if (name == kNoPrint) continue;  // Deliberately skipped register

      char buf[250];
      snprintf(buf, sizeof(buf), "%s=%" PRIxPTR, name, value);

      // Wrap at 80 characters.
      const size_t buf_len = strlen(buf);
      if (line_len + 1 + buf_len >= 80) {
        strcpy(line + line_len, "\n");
        writer(line, writer_arg);

        strcpy(line, " ");
        line_len = 1;
      }

      strcpy(line + line_len, " ");
      line_len += 1;
      memcpy(line + line_len, buf, buf_len + 1);
      line_len += buf_len;
    }

    strcpy(line + line_len, "\n");
    writer(line, writer_arg);
  }
#else
  writer("Register dump on this platform in not yet supported\n", writer_arg);
#endif  // __linux__ && !__arm__
}

#if defined(__linux__)
void DumpRegisterContext(
    void* vuc, absl::FunctionRef<void(absl::string_view, uintptr_t)> fn) {
  uintptr_t value;
  const char* name;
  for (int reg = 0; GetRegister(reg, vuc, &value, &name); ++reg) {
    if (name != kNoPrint) {
      fn(name, value);
    }
  }
}
#endif  // defined(__linux__)

#ifdef __linux__
// Helper to format and dump a single address map line.
static void DumpAddressMapLine(DebugWriter* writer, void* writer_arg,
                               char* out_buffer, const size_t out_buf_size,
                               const uint64_t begin, const uint64_t end,
                               const char* const filename, const uint64_t pos) {
  // Print out the mapping, with the file offset if nonzero.
  int n = snprintf(out_buffer, out_buf_size, "  %08llx-%08llx: %s",
                   static_cast<unsigned long long>(begin),  // NOLINT
                   static_cast<unsigned long long>(end),    // NOLINT
                   filename);
  if (n < 0 || static_cast<size_t>(n) >= out_buf_size) {
    return;
  }
  if (pos == 0) {
    // Append a newline.
    if (static_cast<size_t>(n + 1) < out_buf_size) {
      out_buffer[n] = '\n';
      out_buffer[n + 1] = '\0';
    }
  } else {
    // Append offset.
    snprintf(out_buffer + n, out_buf_size - n, " (@%llx)\n",
             static_cast<unsigned long long>(pos));  // NOLINT
  }
  writer(out_buffer, writer_arg);
}

// Replaces common prefix (like "/google/obj/.../k8-dbg/" with "$build")
// and prints "build=..." line if it changed.
// Exposed for testing / fuzzing.
void CollapseBuildPrefix(char* filename, char* dir, size_t dir_size,
                         char* out_buffer, size_t out_buffer_size,
                         DebugWriter* writer, void* writer_arg) {
  char* ptr = nullptr;
  size_t len = 0;
  for (const absl::string_view q : {"", "-asan", "-msan", "-tsan"}) {
    for (const absl::string_view p : {"-fastbuild", "-opt", "-dbg"}) {
      char suffix[128];
      absl::SNPrintF(suffix, sizeof(suffix), "%s%s/", p, q);
      ptr = strstr(filename, suffix);
      if (ptr != nullptr) {
        len = strlen(suffix);
        break;
      }
    }
    if (ptr != nullptr) break;
  }
  if (ptr != nullptr) {
    char* end = ptr + len - 1;
    // Check that the prefix being replaced with "$build" fits in-place.
    constexpr absl::string_view kBuild = "$build";
    const size_t prefix_len = end - filename;
    if (kBuild.size() > prefix_len) return;

    const size_t max_size = std::min<size_t>(end - filename, dir_size - 1);
    if (memcmp(dir, filename, max_size) != 0 || dir[max_size] != '\0') {
      strncpy(dir, filename, max_size);
      dir[max_size] = '\0';
      snprintf(out_buffer, out_buffer_size, "  build=%s\n", dir);
      writer(out_buffer, writer_arg);
    }
    // filename and end alias each other, so move the rest of the string first
    // to avoid overwriting it with "$build".
    size_t rest_len = strlen(end);
    memmove(filename + kBuild.size(), end, rest_len + 1);
    memcpy(filename, kBuild.data(), kBuild.size());
  }
}
#endif  // __linux__

void DumpAddressMap(absl::FunctionRef<void(const AddressMapEntry&)> fn) {
#ifdef __linux__
  ProcMapsIterator::Buffer* maps_buffer = nullptr;
  if (InFailureSignalHandler()) {
    static ProcMapsIterator::Buffer static_proc_maps_buffer;
    maps_buffer = &static_proc_maps_buffer;
  }
  ProcMapsIterator it(0, maps_buffer);
  if (!it.Valid()) {
    return;
  }

  uint64_t begin, end, pos;
  char *filename, *flags;
  const bool dump_all_maps_on_failure =
      absl::GetFlag(FLAGS_dump_all_maps_on_failure);
  while (it.Next(&begin, &end, &flags, &pos, nullptr, &filename)) {
    if (filename != nullptr && filename[0] == '\0') {
      const void* pbegin = reinterpret_cast<const void*>(begin);
      const void* pend = reinterpret_cast<const void*>(end);
      uint64_t position;
      const char* cfilename;
      if (absl::debugging_internal::GetFileMappingHint(&pbegin, &pend,
                                                       &position, &cfilename)) {
        begin = reinterpret_cast<uint64_t>(pbegin);
        end = reinterpret_cast<uint64_t>(pend);
        pos = position;
        filename = const_cast<char*>(cfilename);
      }
    }

    if (dump_all_maps_on_failure || (flags[2] == 'x' && filename[0] != '\0')) {
      fn(AddressMapEntry{
          .begin = begin,
          .end = end,
          .offset = pos,
          .file = filename != nullptr ? absl::string_view(filename)
                                      : absl::string_view(),
      });
    }
  }
#else
  (void)fn;
#endif  // __linux__
}

void WriteAddressMapEntry(const AddressMapEntry& entry, absl::Span<char> dir,
                          DebugWriter* writer, void* writer_arg) {
#ifdef __linux__
  static constexpr size_t kOutBufSize = PATH_MAX + 250;
  char filename_buf[kOutBufSize];
  const size_t copy_len =
      std::min<size_t>(entry.file.size(), sizeof(filename_buf) - 1);
  memcpy(filename_buf, entry.file.data(), copy_len);
  filename_buf[copy_len] = '\0';

  char out_buffer[kOutBufSize];
  CollapseBuildPrefix(filename_buf, dir.data(), dir.size(), out_buffer,
                      sizeof(out_buffer), writer, writer_arg);
  DumpAddressMapLine(writer, writer_arg, out_buffer, sizeof(out_buffer),
                     entry.begin, entry.end, filename_buf, entry.offset);
#else
  (void)entry;
  (void)dir;
  (void)writer;
  (void)writer_arg;
#endif  // __linux__
}

// Dump a list of executable mappings (mostly shared libraries) to writer.
// Currently Linux-only; grovels through /proc/self/maps.
// Async-termination-safe (acquires no locks),
// but not async-signal-safe (because it can set errno).
void DumpAddressMap(DebugWriter* writer, void* writer_arg) {
#ifdef __linux__

  std::unique_ptr<char[]> alloced_out_buffer;
  std::unique_ptr<char[]> alloced_dir_buffer;
  char* out_buffer;
  char* dir;
  ProcMapsIterator::Buffer* maps_buffer;
  static const size_t kOutBufSize = PATH_MAX + 250;

  if (InFailureSignalHandler()) {
    // We're in a signal handler so we may not have much stack space,
    // nor can we do dynamic allocation.
    // Use statically reserved buffers, which is safe here because only one
    // thread can be in the signal handler at once.
    static ProcMapsIterator::Buffer static_proc_maps_buffer;
    static char static_out_buffer[kOutBufSize];
    maps_buffer = &static_proc_maps_buffer;
    out_buffer = static_out_buffer;
    static char dir_buffer[kOutBufSize];
    dir = dir_buffer;
  } else {
    // Dynamically allocate the output buffer; ProcMapsIterator will
    // allocate its own buffer
    alloced_out_buffer = std::make_unique<char[]>(kOutBufSize);
    maps_buffer = nullptr;
    out_buffer = alloced_out_buffer.get();
    alloced_dir_buffer = std::make_unique<char[]>(kOutBufSize);
    dir = alloced_dir_buffer.get();
  }
  ProcMapsIterator it(0, maps_buffer);

  if (it.Valid()) {
    writer("--- Memory map: ---\n", writer_arg);

    uint64_t begin, end, pos;
    char *filename, *flags;

    const bool dump_all_maps_on_failure =
        absl::GetFlag(FLAGS_dump_all_maps_on_failure);
    while (it.Next(&begin, &end, &flags, &pos, nullptr, &filename)) {
      if (filename != nullptr && filename[0] == '\0') {
        // Get the pre-hugepage text/hugepage data mappings that we stored.
        const void* pbegin = reinterpret_cast<const void*>(begin);
        const void* pend = reinterpret_cast<const void*>(end);
        uint64_t position;
        const char* cfilename;
        if (absl::debugging_internal::GetFileMappingHint(
                &pbegin, &pend, &position, &cfilename)) {
          begin = reinterpret_cast<uint64_t>(pbegin);
          end = reinterpret_cast<uint64_t>(pend);
          pos = position;
          filename = const_cast<char*>(cfilename);
        }
      }

      // Only print executable maps unless we're asked for all of them.
      if ((dump_all_maps_on_failure) ||
          (flags[2] == 'x' && filename[0] != '\0')) {
        CollapseBuildPrefix(filename, dir, kOutBufSize, out_buffer, kOutBufSize,
                            writer, writer_arg);

        DumpAddressMapLine(writer, writer_arg, out_buffer, kOutBufSize, begin,
                           end, filename, pos);
      }
    }
  }
#endif  // __linux__
}

// The %p field width for printf() functions is two characters per byte,
// and two extra for the leading "0x".
static const int kPrintfPointerFieldWidth = 2 + 2 * sizeof(void*);

// Print a program counter and its symbol name.
static void DumpPCAndSymbol(DebugWriter* writer, void* writer_arg,
                            void* const pc) {
  char tmp[1024];
  const char* symbol = "(unknown)";
  // Symbolizes the previous address of pc because pc may be in the
  // next function.  The overrun happens when the function ends with
  // a call to a function annotated noreturn (e.g. CHECK).
  // If symbolization of pc-1 fails, also try pc on the off-chance
  // that we crashed on the first instruction of a function (that
  // actually happens very often e.g. __restore_rt).
  const uintptr_t prev_pc = reinterpret_cast<uintptr_t>(pc) - 1;
  if (absl::Symbolize(reinterpret_cast<char*>(prev_pc), tmp, sizeof(tmp)) ||
      absl::Symbolize(pc, tmp, sizeof(tmp))) {
    symbol = tmp;
  }
  char buf[1024];
  snprintf(buf, sizeof(buf), "    @ %*p  %s\n", kPrintfPointerFieldWidth, pc,
           symbol);
  writer(buf, writer_arg);
}

static void DumpPC(DebugWriter* writer, void* writer_arg, void* const pc) {
  char buf[100];
  snprintf(buf, sizeof(buf), "    @ %*p\n", kPrintfPointerFieldWidth, pc);
  writer(buf, writer_arg);
}

// Async-signal safe mmap allocator.
static void* Allocate(size_t num_bytes) {
#if __linux__
  void* p = mmap(nullptr, num_bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
#else
  return nullptr;
#endif  // __linux__
}

static void Deallocate(void* p, size_t size) {
#if __linux__
  munmap(p, size);
#endif  // __linux__
}

// Dump current stack trace as directed by writer.
// Make sure this function is not inlined to avoid skipping too many top frames.
ABSL_ATTRIBUTE_NOINLINE
void DumpStackTrace(int skip_count, DebugWriter* writer, void* writer_arg) {
  absl::debugging_internal::DumpStackTrace(
      skip_count + 1, absl::GetFlag(FLAGS_dump_stack_frames_limit),
      g_symbolize_stacktrace.load(std::memory_order_relaxed), writer,
      writer_arg);
  ABSL_BLOCK_TAIL_CALL_OPTIMIZATION();
}

void DumpPCAndStackTrace(void* const pc, void* const stack[], int depth,
                         DebugWriter* writer, void* writer_arg) {
  if (pc != nullptr) {
    if (absl::GetFlag(FLAGS_symbolize_stacktrace)) {
      DumpPCAndSymbol(writer, writer_arg, pc);
    } else {
      DumpPC(writer, writer_arg, pc);
    }
  }
  for (int i = 0; i < depth; i++) {
    if (absl::GetFlag(FLAGS_symbolize_stacktrace)) {
      DumpPCAndSymbol(writer, writer_arg, stack[i]);
    } else {
      DumpPC(writer, writer_arg, stack[i]);
    }
  }
}

// As of LLVM commit <link>,
// CFI functions are inlinable in the ThinLTO backend. As a result, these
// wrappers were inlined into their callers, causing stack unwinding to skip an
// extra caller frame. Prevent inlining to ensure their stack frames are
// preserved when calculating `skip_count`.
ABSL_ATTRIBUTE_NOINLINE ABSL_ATTRIBUTE_NO_TAIL_CALL std::string
CurrentStackTrace() {
  std::string result = "Stack trace:\n";
  DumpStackTrace(1, DebugWriteToString, &result);
  ABSL_BLOCK_TAIL_CALL_OPTIMIZATION();
  return result;
}

ABSL_ATTRIBUTE_NOINLINE ABSL_ATTRIBUTE_NO_TAIL_CALL void
SavedStackTrace::CreateCurrent(int skip_count) {
  depth_ = absl::GetStackTrace(stack_, std::size(stack_), 1 + skip_count);
}

// Convenient wrapper around DumpPCAndFrameSizesAndSymbol() for signal
// handlers. "noinline" so that GetStackFrames() skips the top-most stack
// frame for this function.
ABSL_ATTRIBUTE_NOINLINE void DumpPCAndStackTraceForSignalHandler(
    void* const uc, DebugWriter* writer, void* writer_arg) {
  void* const pc = base::GetPC(uc);
  void* stack_buf[kDefaultDumpStackFramesLimit];
  int frame_sizes_buf[kDefaultDumpStackFramesLimit];

  void** stack = stack_buf;
  int* frame_sizes = frame_sizes_buf;
  int num_stack = kDefaultDumpStackFramesLimit;
  size_t allocated_bytes = 0;

  const int dump_stack_frames_limit =
      absl::GetFlag(FLAGS_dump_stack_frames_limit);
  if (dump_stack_frames_limit <= num_stack) {
    // User requested fewer frames than we already have space for.
    num_stack = dump_stack_frames_limit;
  } else {
    // Get space for frame pointers and sizes in one allocation.
    size_t needed_bytes =
        dump_stack_frames_limit * (sizeof(stack[0]) + sizeof(frame_sizes[0]));
    void* p = Allocate(needed_bytes);
    if (p != nullptr) {  // We got the space.
      num_stack = dump_stack_frames_limit;
      stack = static_cast<void**>(p);
      // Frame sizes immediately follow frame pointers.
      frame_sizes = reinterpret_cast<int*>(&stack[num_stack]);
      allocated_bytes = needed_bytes;
    }
  }

  int min_dropped_frames;
  int depth = absl::GetStackFramesWithContext(
      stack + 1,
      frame_sizes + 1,  // Reserve stack[0] for pc.
      num_stack - 1,
      1,  // Do not include this function in stack trace.
      uc, &min_dropped_frames);
  absl::debugging_internal::DumpPCAndFrameSizesAndStackTrace(
      pc, stack + 1, frame_sizes + 1, depth, min_dropped_frames,
      absl::GetFlag(FLAGS_symbolize_stacktrace), writer, writer_arg);
  auto hook = absl::debugging_internal::GetDebugStackTraceHook();
  if (hook != nullptr) {
    int start = 1;
    if (pc != nullptr) {
      stack[0] = pc;
      start = 0;
      depth++;
    }
    hook(stack + start, depth, pc, writer, writer_arg);
  }
  if (allocated_bytes != 0) Deallocate(stack, allocated_bytes);
}

}  // namespace base
