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

#include "gloop/util/symbolize/elf_reader.h"

#include <dirent.h>
#include <elf.h>
#include <endian.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/log_severity.h"
#include "absl/flags/declare.h"
#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "gloop/base/init_google.h"
#include "gloop/base/log_file_flags.h"
#include "gloop/base/proc_maps.h"
#include "gloop/base/strerror.h"
#include "gloop/testing/production_stub/testvalue.h"
#include "gloop/util/symbolize/symbolize-inl.h"
#include "gloop/util/symbolize/symbolize.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using absl::ScopedMockLog;
using testing::_;
using testing::ContainerEq;
using testing::HasSubstr;
using testing::UnorderedElementsAre;
using util::ElfReader;
using util::SymbolMap;

ABSL_FLAG(std::string, input, "",
          "Dump symbols in the input file, if it's not empty.");
ABSL_DECLARE_FLAG(bool, elfreader_process_dynsyms);

namespace {
// Flags to select a particular flavor of ELF binary.
enum ElfBinaryFlavor {
  ELF32 = 1 << 0,
  ELF64 = 1 << 1,
  RDYNAMIC = 1 << 2,
  STRIPPED = 1 << 3,
  HAS_DEBUG_INFO = 1 << 4,
  MANY_SECTIONS = 1 << 5,
  SPLIT_TEXT_SECTIONS = 1 << 6,
};

// Checks if the file name is likely an executable of the running program.
// Not very rigorous but good enough here.
bool FileNameIsLikelySelfExec(const char* file_name) {
  return strstr(file_name, "elf_reader_unittest") != nullptr;
}

// Checks if the file name is likely a dynamic shared object (DSO).
// Not very rigorous but good enough here.
bool FileNameIsLikelyDSO(const char* file_name) {
  int file_name_length = strlen(file_name);
  // Check if the file name ends with .so.
  return (file_name_length >= 3 &&
          strcmp(file_name + file_name_length - 3, ".so") == 0);
}

TEST(ElfReader, IsNativeElfFile) {
  // Test a text file and a file that doesn't exist. These should not
  // be valid ELF files.
  EXPECT_FALSE(ElfReader("/proc/cpuinfo").IsNativeElfFile());
  EXPECT_FALSE(ElfReader("/some_garbage_file").IsNativeElfFile());

  // This unittest has to be a native ELF file, or it couldn't be
  // running.
  EXPECT_TRUE(ElfReader("/proc/self/exe").IsNativeElfFile());

  // Iterate over all of the code maps loaded into this process. They
  // should all be native as well.
  ProcMapsIterator it(0);
  if (it.Valid()) {
    uint64_t begin, end, pos;
    char *file_name, *flags;
    while (it.Next(&begin, &end, &flags, &pos, nullptr, &file_name)) {
      // Not our problem, since we handle these gracefully, but might
      // as well check that the iterator still returns these as
      // valid.
      EXPECT_NE(flags[0], '\0');
      EXPECT_NE(flags[1], '\0');
      EXPECT_NE(file_name, nullptr);

      // Collect only executable maps, and exclude maps like "[heap]",
      // which don't correspond to files.  Sometimes files like
      // /var/db/nscd/passwd are mapped with an executable flag for
      // some reason (this happened on x86_64), hence we only collect maps with
      // file names likely to be an executable or dynamic shared object.
      if ((flags[2] == 'x' && file_name[0] != '\0' && file_name[0] != '[') &&
          (FileNameIsLikelySelfExec(file_name) ||
           FileNameIsLikelyDSO(file_name))) {
        ElfReader reader(file_name);
        EXPECT_TRUE(reader.IsNativeElfFile());
      }
    }
  }
}

// Returns the file descriptors open in this process that refer to the same
// file (device and inode) as `path`.
std::vector<int> FdsReferringTo(const std::string& path) {
  struct stat target;
  PCHECK(stat(path.c_str(), &target) == 0) << path;
  std::vector<int> fds;
  DIR* dir = opendir("/proc/self/fd");
  PCHECK(dir != nullptr);
  while (const struct dirent* entry = readdir(dir)) {
    int fd;
    struct stat st;
    if (absl::SimpleAtoi(entry->d_name, &fd) && fstat(fd, &st) == 0 &&
        st.st_dev == target.st_dev && st.st_ino == target.st_ino) {
      fds.push_back(fd);
    }
  }
  PCHECK(closedir(dir) == 0);
  return fds;
}

TEST(ElfReader, OpensFileWithCloexec) {
  // Use a freshly created file that nothing else has open, so that any
  // descriptor referring to it was opened by ElfReader, regardless of what
  // other threads in this process are doing. The contents don't matter:
  // ElfReader keeps the file open for its lifetime even if it isn't ELF.
  std::string path =
      absl::StrCat(testing::TempDir(), "elf_reader_cloexec_XXXXXX");
  const int tmp_fd = mkstemp(path.data());
  ASSERT_TRUE(tmp_fd != -1)  // NOLINT(readability/check)
      << base::StrError(errno);
  ASSERT_EQ(close(tmp_fd), 0);

  ElfReader reader(path);
  const std::vector<int> fds = FdsReferringTo(path);
  ASSERT_FALSE(fds.empty()) << "ElfReader has no descriptor open for " << path;
  for (int fd : fds) {
    const int fd_flags = fcntl(fd, F_GETFD);
    ASSERT_TRUE(fd_flags != -1) << "fd=" << fd;  // NOLINT(readability/check)
    EXPECT_TRUE((fd_flags & FD_CLOEXEC) != 0)    // NOLINT(readability/check)
        << "FD_CLOEXEC is not set on fd " << fd;
  }
}

TEST(ElfReader, IsNonStrippedELFBinaryOpensFileWithCloexec) {
  std::string path =
      absl::StrCat(testing::TempDir(), "elf_reader_non_stripped_XXXXXX");
  const int tmp_fd = mkstemp(path.data());
  ASSERT_TRUE(tmp_fd != -1)  // NOLINT(readability/check)
      << base::StrError(errno);
  ASSERT_EQ(close(tmp_fd), 0);

  testing::testvalue::Enable();
  int callback_calls = 0;
  testing::testvalue::ScopedSetCallback<int> check_fd(
      "elf_reader_non_stripped_fd", [&callback_calls](int* fd) {
        ++callback_calls;
        const int fd_flags = fcntl(*fd, F_GETFD);
        ASSERT_TRUE(fd_flags != -1)  // NOLINT(readability/check)
            << "fd=" << *fd;
        EXPECT_TRUE((fd_flags & FD_CLOEXEC) != 0)  // NOLINT(readability/check)
            << "FD_CLOEXEC is not set on fd " << *fd;
      });
  EXPECT_FALSE(ElfReader::IsNonStrippedELFBinary(path));
  EXPECT_EQ(callback_calls, 1);
  EXPECT_FALSE(ElfReader::IsNonDebugStrippedELFBinary(path));
  EXPECT_EQ(callback_calls, 2);
}

TEST(ElfReader, NonexistentFile) {
  ScopedMockLog log;
  std::string nonexistent_file = "this_file_does_not_exist";
  EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _,
                       HasSubstr("Could not open " + nonexistent_file)));
  log.StartCapturingLogs();
  ElfReader reader(nonexistent_file);  // Generates warning after open fails.
}

TEST(ElfReader, IgnoreVdso) {
  ScopedMockLog log;
  EXPECT_CALL(log, Log(_, _, _)).Times(0);  // No log messages expected.
  log.StartCapturingLogs();
  ElfReader reader("[vdso]");
}

TEST(ElfReader, IgnoreVsyscall) {
  ScopedMockLog log;
  EXPECT_CALL(log, Log(_, _, _)).Times(0);  // No log messages expected.
  log.StartCapturingLogs();
  ElfReader reader("[vsyscall]");
}

TEST(ElfReader, StaticExecutableWithoutDynsymDoesNotLog) {
  // Build a minimal valid 64-bit static ET_EXEC ELF image with a PT_LOAD
  // segment, no PT_DYNAMIC segment, and no .symtab / .dynsym sections.
  constexpr char kShStrTab[] = "\0.shstrtab";
  struct Image {
    Elf64_Ehdr ehdr;
    Elf64_Phdr phdr;
    char shstrtab[sizeof(kShStrTab)];
    alignas(8) Elf64_Shdr shdrs[2];
  } image = {};

  memcpy(image.ehdr.e_ident, ELFMAG, SELFMAG);
  image.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  image.ehdr.e_ident[EI_DATA] =
      (__BYTE_ORDER == __BIG_ENDIAN) ? ELFDATA2MSB : ELFDATA2LSB;
  image.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  image.ehdr.e_type = ET_EXEC;
#if defined(__x86_64__)
  image.ehdr.e_machine = EM_X86_64;
#elif defined(__aarch64__)
  image.ehdr.e_machine = EM_AARCH64;
#elif defined(__riscv)
  image.ehdr.e_machine = EM_RISCV;
#else
  image.ehdr.e_machine = EM_NONE;
#endif
  image.ehdr.e_version = EV_CURRENT;
  image.ehdr.e_phoff = offsetof(Image, phdr);
  image.ehdr.e_shoff = offsetof(Image, shdrs);
  image.ehdr.e_ehsize = sizeof(Elf64_Ehdr);
  image.ehdr.e_phentsize = sizeof(Elf64_Phdr);
  image.ehdr.e_phnum = 1;
  image.ehdr.e_shentsize = sizeof(Elf64_Shdr);
  image.ehdr.e_shnum = 2;
  image.ehdr.e_shstrndx = 1;

  image.phdr.p_type = PT_LOAD;
  image.phdr.p_flags = PF_R | PF_X;
  image.phdr.p_offset = 0;
  image.phdr.p_vaddr = 0x400000;
  image.phdr.p_paddr = 0x400000;
  image.phdr.p_filesz = sizeof(Image);
  image.phdr.p_memsz = sizeof(Image);
  image.phdr.p_align = 0x1000;

  memcpy(image.shstrtab, kShStrTab, sizeof(kShStrTab));
  image.shdrs[1].sh_name = 1;
  image.shdrs[1].sh_type = SHT_STRTAB;
  image.shdrs[1].sh_offset = offsetof(Image, shstrtab);
  image.shdrs[1].sh_size = sizeof(kShStrTab);
  image.shdrs[1].sh_addralign = 1;

  std::string path =
      absl::StrCat(testing::TempDir(), "elf_reader_static_exec_XXXXXX");
  const int fd = mkstemp(path.data());
  ASSERT_NE(fd, -1) << base::StrError(errno);
  ASSERT_EQ(write(fd, &image, sizeof(image)),
            static_cast<ssize_t>(sizeof(image)));
  ASSERT_EQ(close(fd), 0);

  class NoopSink : public ElfReader::SymbolSink {
   public:
    void AddSymbol(const char*, uint64_t, uint64_t, int, int, int) override {}
  };

  absl::SetFlag(&FLAGS_elfreader_process_dynsyms, true);
  ScopedMockLog log;
  EXPECT_CALL(log, Log(_, _, _)).Times(0);
  log.StartCapturingLogs();

  ElfReader reader(path);
  EXPECT_TRUE(reader.IsElf64File());
  EXPECT_TRUE(reader.IsExecutableFile());
  NoopSink sink;
  reader.VisitSymbols(&sink);
  std::unique_ptr<SymbolMap> symbol_map(util::SymbolMap::GetEmpty());
  reader.AddSymbols(symbol_map.get(), 0, 0, 0);

  unlink(path.c_str());
}

// Returns the bytes of `value`.
template <typename T>
std::string BytesOf(const T& value) {
  return std::string(reinterpret_cast<const char*>(&value), sizeof(value));
}

TEST(ElfReader, ReadsMisalignedStructures) {
  // Build a 64-bit ELF file whose .symtab, .dynsym and .rela.plt sections
  // start 4 bytes past a multiple of 8 (the alignment of Elf64_Sym and
  // Elf64_Rela), and whose build ID note starts 2 bytes past a multiple of 4
  // (the alignment of Elf64_Nhdr). The file has no program headers, so that
  // ElfReader visits .dynsym, and is for x86_64, so that ElfReader reads its
  // PLT relocations.
  enum : Elf64_Half {
    kText = 1,
    kSymTab,
    kStrTab,
    kNote,
    kDynSym,
    kDynStr,
    kPlt,
    kRelaPlt,
    kShStrTab,
  };
  std::string file(sizeof(Elf64_Ehdr), '\0');
  std::vector<Elf64_Shdr> shdrs(1);  // Section 0 is all zeros.
  std::string shstrtab(1, '\0');
  // Appends section `index`, starting `misalignment` bytes past a multiple of
  // 8.
  auto add_section = [&](Elf64_Half index, absl::string_view name,
                         Elf64_Word type, absl::string_view contents,
                         size_t misalignment) {
    CHECK_EQ(shdrs.size(), index);
    Elf64_Shdr& shdr = shdrs.emplace_back();
    shdr.sh_name = shstrtab.size();
    absl::StrAppend(&shstrtab, name, absl::string_view("\0", 1));
    shdr.sh_type = type;
    shdr.sh_offset = (file.size() + 7) / 8 * 8 + misalignment;
    shdr.sh_size = contents.size();
    shdr.sh_addralign = 1;
    file.resize(shdr.sh_offset);
    file.append(contents);
  };
  auto symbol = [](Elf64_Word name, Elf64_Half shndx, Elf64_Addr value,
                   Elf64_Xword size) {
    Elf64_Sym sym = {};
    sym.st_name = name;
    sym.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
    sym.st_shndx = shndx;
    sym.st_value = value;
    sym.st_size = size;
    return BytesOf(sym);
  };

  add_section(kText, ".text", SHT_PROGBITS, std::string(0x30, '\0'), 0);
  // Load .text at its file offset, so that symbols load at their st_value.
  const uint64_t text_addr = shdrs[kText].sh_offset;
  shdrs[kText].sh_addr = text_addr;
  shdrs[kText].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
  add_section(
      kSymTab, ".symtab", SHT_SYMTAB,
      absl::StrCat(BytesOf(Elf64_Sym{}), symbol(1, kText, text_addr, 0x10),
                   symbol(5, kText, text_addr + 0x10, 0x20)),
      4);
  shdrs[kSymTab].sh_link = kStrTab;
  shdrs[kSymTab].sh_entsize = sizeof(Elf64_Sym);
  add_section(kStrTab, ".strtab", SHT_STRTAB,
              absl::string_view("\0foo\0bar\0", 9), 0);
  Elf64_Nhdr nhdr = {};
  nhdr.n_namesz = 4;
  nhdr.n_descsz = 4;
  nhdr.n_type = NT_GNU_BUILD_ID;
  add_section(kNote, ".note.gnu.build-id", SHT_NOTE,
              absl::StrCat(BytesOf(nhdr),
                           absl::string_view("GNU\0\x01\x23\x45\x67", 8)),
              2);
  add_section(kDynSym, ".dynsym", SHT_DYNSYM,
              absl::StrCat(BytesOf(Elf64_Sym{}), symbol(1, SHN_UNDEF, 0, 0)),
              4);
  shdrs[kDynSym].sh_link = kDynStr;
  shdrs[kDynSym].sh_entsize = sizeof(Elf64_Sym);
  add_section(kDynStr, ".dynstr", SHT_STRTAB, absl::string_view("\0puts\0", 6),
              0);
  // PLT0 and the PLT entry of "puts", 16 bytes each on x86_64.
  add_section(kPlt, ".plt", SHT_PROGBITS, std::string(32, '\0'), 0);
  shdrs[kPlt].sh_addr = 0x2000;
  shdrs[kPlt].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
  Elf64_Rela rela = {};
  rela.r_info = ELF64_R_INFO(1, R_X86_64_JUMP_SLOT);
  add_section(kRelaPlt, ".rela.plt", SHT_RELA, BytesOf(rela), 4);
  shdrs[kRelaPlt].sh_link = kDynSym;
  shdrs[kRelaPlt].sh_entsize = sizeof(Elf64_Rela);
  add_section(kShStrTab, ".shstrtab", SHT_STRTAB, "", 0);
  shdrs[kShStrTab].sh_size = shstrtab.size();
  file.append(shstrtab);

  Elf64_Ehdr ehdr = {};
  memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
  ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  ehdr.e_ident[EI_DATA] =
      (__BYTE_ORDER == __BIG_ENDIAN) ? ELFDATA2MSB : ELFDATA2LSB;
  ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  ehdr.e_type = ET_DYN;
  ehdr.e_machine = EM_X86_64;
  ehdr.e_version = EV_CURRENT;
  ehdr.e_shoff = (file.size() + 7) / 8 * 8;
  ehdr.e_ehsize = sizeof(Elf64_Ehdr);
  ehdr.e_shentsize = sizeof(Elf64_Shdr);
  ehdr.e_shnum = shdrs.size();
  ehdr.e_shstrndx = kShStrTab;
  file.resize(ehdr.e_shoff);
  for (const Elf64_Shdr& shdr : shdrs) file.append(BytesOf(shdr));
  file.replace(0, sizeof(ehdr), BytesOf(ehdr));

  std::string path =
      absl::StrCat(testing::TempDir(), "elf_reader_misaligned_XXXXXX");
  const int fd = mkstemp(path.data());
  ASSERT_NE(fd, -1) << base::StrError(errno);
  ASSERT_EQ(write(fd, file.data(), file.size()),
            static_cast<ssize_t>(file.size()));
  ASSERT_EQ(close(fd), 0);

  absl::SetFlag(&FLAGS_elfreader_process_dynsyms, true);
  ElfReader reader(path);
  ASSERT_TRUE(reader.IsElf64File());

  using MapSymbol = std::tuple<std::string, uint64_t, uint64_t>;
  std::unique_ptr<SymbolMap> symbol_map(SymbolMap::GetEmpty());
  reader.AddSymbols(symbol_map.get(), 0, 0, 0);
  std::vector<MapSymbol> map_symbols;
  std::unique_ptr<SymbolMap::Iterator> it(symbol_map->GetIterator());
  for (; !it->done(); it->Next()) {
    map_symbols.emplace_back(it->name(), it->start(), it->size());
  }
  EXPECT_THAT(map_symbols,
              testing::ElementsAre(MapSymbol{"foo", text_addr, 0x10},
                                   MapSymbol{"bar", text_addr + 0x10, 0x20}));

  using VisitedSymbol = std::tuple<std::string, uint64_t, uint64_t, int>;
  class Sink : public ElfReader::SymbolSink {
   public:
    void AddSymbol(const char* name, uint64_t address, uint64_t size,
                   int binding, int type, int section) override {
      symbols_.emplace_back(name, address, size, section);
    }
    const std::vector<VisitedSymbol>& symbols() const { return symbols_; }

   private:
    std::vector<VisitedSymbol> symbols_;
  };
  Sink sink;
  reader.VisitSymbols(&sink);
  EXPECT_THAT(
      sink.symbols(),
      UnorderedElementsAre(VisitedSymbol{"foo", text_addr, 0x10, kText},
                           VisitedSymbol{"bar", text_addr + 0x10, 0x20, kText},
                           VisitedSymbol{"puts", 0, 0, SHN_UNDEF},
                           VisitedSymbol{"puts@plt", 0x2010, 16, kPlt}));

  EXPECT_EQ(reader.GetBuildId(), "01234567");

  unlink(path.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  absl::SetFlag(&FLAGS_logtostderr, true);
  InitGoogle(argv[0], &argc, &argv, true);

  // Dumps symbols and exits if FLAGS_input is not empty.
  if (!absl::GetFlag(FLAGS_input).empty()) {
    ElfReader reader(absl::GetFlag(FLAGS_input));
    std::unique_ptr<SymbolMap> symbol_map(util::SymbolMap::GetEmpty());
    reader.AddSymbols(symbol_map.get(), 0, 0, 0);

    std::unique_ptr<SymbolMap::Iterator> iter(symbol_map->GetIterator());
    while (!iter->done()) {
      absl::PrintF("0x%08x 0x%08x %s\n", iter->start(), iter->size(),
                   iter->name());
      iter->Next();
    }
    return 0;
  }
  return RUN_ALL_TESTS();
}
