// SPDX-License-Identifier: GPL-3.0-or-later
//
// Checks against misbehaving guest code and damaged files (issue #18): the
// guard after guest memory, the memory kept across a reboot, and the UART's
// line buffer.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "hw/exi.h"
#include "os/reboot.h"
#include "ppc/memory.h"
#include "test_temp.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace gekko;

namespace {

std::size_t page_size() {
#ifdef _WIN32
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  return info.dwPageSize;
#else
  return static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
}

// Whether the host has the page at `p` reserved or mapped (whatever its
// protection).
bool reserved(u8* p) {
#ifdef _WIN32
  MEMORY_BASIC_INFORMATION mbi{};
  return VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.State != MEM_FREE;
#else
  return msync(p, page_size(), MS_ASYNC) == 0;  // ENOMEM where nothing is mapped
#endif
}

void write_bytes(const fs::path& path, const std::string& bytes) { std::ofstream(path, std::ios::binary) << bytes; }

std::string le32(u32 v) {
  std::string s;
  for (int shift = 0; shift < 32; shift += 8) s += static_cast<char>(v >> shift);
  return s;
}

// A reboot file as save_reboot writes it, with any region bounds.
std::string reboot_file(u32 start, u32 end, std::size_t size) {
  return std::string("OGPRBT01") + le32(1) + le32(0) + le32(start) + le32(end) + le32(static_cast<u32>(size)) +
         std::string(size, '\1');
}

// Writes `byte` to the UART through the IPL chip, as the SDK does: a 4-byte
// write command for address 0x800400, then the data.
void uart_write(hw::IplDevice& ipl, char byte) {
  ipl.set_cs(true);
  const u32 command = 0x80000000u | (0x800400u << 6);
  for (int shift = 24; shift >= 0; shift -= 8) {
    u8 b = static_cast<u8>(command >> shift);
    ipl.transfer_byte(b);
  }
  u8 data = static_cast<u8>(byte);
  ipl.transfer_byte(data);
  ipl.set_cs(false);
}

}  // namespace

TEST_CASE("the 64 KiB after guest memory are reserved") {
  ppc::GuestMemory memory;
  REQUIRE(memory.init(ppc::MEM1_SIZE_GAMECUBE));
  u8* const end = memory.base() + (u64{1} << 32);
  CHECK(reserved(end));
  CHECK(reserved(end + ppc::GUARD_SIZE - page_size()));  // the guard's last page
}

TEST_CASE("the memory kept across a reboot must be in MEM1") {
  constexpr u32 kMem1 = 0x03000000;  // 48 MiB, as on the Triforce
  CHECK(os::kept_region_fits(0x811FFF00, 0x81200000, kMem1));
  CHECK(os::kept_region_fits(0xC11FFF00, 0xC1200000, kMem1));
  CHECK(os::kept_region_fits(0x82FFFF00, 0x83000000, kMem1));
  CHECK_FALSE(os::kept_region_fits(0x82FFFF00, 0x83000100, kMem1));  // runs past the end
  CHECK_FALSE(os::kept_region_fits(0x83000000, 0x83000100, kMem1));  // past the end
  CHECK_FALSE(os::kept_region_fits(0x90000000, 0x90000100, kMem1));
  CHECK_FALSE(os::kept_region_fits(0xCC000000, 0xCC000100, kMem1));  // hardware registers
  CHECK_FALSE(os::kept_region_fits(0xE0000000, 0xE0000100, kMem1));  // the locked cache
  CHECK_FALSE(os::kept_region_fits(0x00001000, 0x00001100, kMem1));  // physical: the game's are made cached first
  CHECK_FALSE(os::kept_region_fits(0x81200000, 0x81200000, kMem1));  // empty
  CHECK_FALSE(os::kept_region_fits(0x81200000, 0x811FFF00, kMem1));  // backwards
}

TEST_CASE("a reboot file whose region doesn't match its size is refused") {
  const fs::path path = opengp_test::temp_dir("hardening_reboot") / "reboot.bin";
  os::Reboot r;
  write_bytes(path, reboot_file(0x811FFF00, 0x81200000, 0x100));
  REQUIRE(os::load_reboot(path.string(), &r));
  CHECK(r.region.size() == 0x100);
  write_bytes(path, reboot_file(0, 0, 0));
  CHECK(os::load_reboot(path.string(), &r));
  write_bytes(path, reboot_file(0x811FFF00, 0x81200000, 0x10));  // larger than its data
  CHECK_FALSE(os::load_reboot(path.string(), &r));
  write_bytes(path, reboot_file(0x811FFF00, 0x811FFF10, 0x100));  // smaller than its data
  CHECK_FALSE(os::load_reboot(path.string(), &r));
  write_bytes(path, reboot_file(0x81200000, 0x811FFF00, 0x100));  // backwards
  CHECK_FALSE(os::load_reboot(path.string(), &r));
}

TEST_CASE("the UART keeps at most one line's worth") {
  hw::IplDevice ipl(opengp_test::temp_dir("hardening_uart").string());
  for (const char c : std::string("hello")) uart_write(ipl, c);
  CHECK(ipl.uart_pending() == 5);
  uart_write(ipl, '\n');
  CHECK(ipl.uart_pending() == 0);
  for (std::size_t i = 0; i < 3 * hw::IplDevice::kMaxUartLine + 10; ++i) uart_write(ipl, 'x');
  CHECK(ipl.uart_pending() == 10);
}
