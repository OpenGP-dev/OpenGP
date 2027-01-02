// SPDX-License-Identifier: GPL-3.0-or-later
//
// Checks against misbehaving guest code and damaged files (issue #18): the
// guard after guest memory, the memory kept across a reboot, and the UART's
// line buffer.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "hw/exi.h"
#include "hw/hardware.h"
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

namespace {

void bb_set_offset(hw::BaseboardDevice& bb, u16 offset) {
  bb.set_cs(true);
  bb.imm_write((u32{0x01} << 24) | (u32{offset} << 8), 4);
  CHECK((bb.imm_read(1) >> 24) == 0x01);
  bb.set_cs(false);
}

void bb_write_byte(hw::BaseboardDevice& bb, u16 offset, u8 val) {
  bb_set_offset(bb, offset);
  bb.set_cs(true);
  bb.imm_write((u32{0x02} << 24) | (u32{val} << 16), 4);
  CHECK((bb.imm_read(1) >> 24) == 0x01);
  bb.set_cs(false);
}

u8 bb_read_byte(hw::BaseboardDevice& bb, u16 offset) {
  bb_set_offset(bb, offset);
  bb.set_cs(true);
  bb.imm_write(u32{0x03} << 24, 4);
  const u32 resp = bb.imm_read(2);
  bb.set_cs(false);
  CHECK((resp >> 24) == 0x01);
  return static_cast<u8>((resp >> 16) & 0xFF);
}

}  // namespace

TEST_CASE("baseboard backup RAM: buffered read/write, DMA, and persistence across reopen") {
  const fs::path path = opengp_test::temp_dir("hardening_exi_backup") / "tribackup_TEST.bin";

  {
    hw::BaseboardDevice bb(path.string());
    // Unwritten offsets read as zero.
    for (u16 i = 0; i < 64; ++i) CHECK(bb_read_byte(bb, i) == 0);

    // Sparse write at offset 0x100 must zero-fill [0..0xFF] and persist when a non-write command runs.
    bb_write_byte(bb, 0x0100, 0x42);
    CHECK(bb_read_byte(bb, 0x0100) == 0x42);  // also flushes dirty range to disk
    CHECK(bb_read_byte(bb, 0x0050) == 0x00);

    // File on disk must already contain the flushed write before destruction.
    std::ifstream f(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(bytes.size() == 0x0101);
    CHECK(static_cast<u8>(bytes[0x0000]) == 0x00);
    CHECK(static_cast<u8>(bytes[0x0100]) == 0x42);

    // Write full 32 KiB via byte-by-byte BB_BACKUP_WRITE.
    for (u32 i = 0; i < 32768; ++i) {
      bb_write_byte(bb, static_cast<u16>(i), static_cast<u8>((i * 13 + 7) & 0xFF));
    }
    // Overwrite a slice via DMA and verify byte-reads see it immediately.
    std::vector<u8> dma_in(256);
    for (std::size_t i = 0; i < dma_in.size(); ++i) dma_in[i] = static_cast<u8>(0xF0 ^ i);
    bb_set_offset(bb, 0x0400);
    bb.dma_write(dma_in.data(), static_cast<u32>(dma_in.size()));
    for (u16 i = 0; i < 256; ++i) CHECK(bb_read_byte(bb, static_cast<u16>(0x0400 + i)) == static_cast<u8>(0xF0 ^ i));
  }

  // Reopen in a brand-new BaseboardDevice instance and verify every single byte persisted.
  {
    hw::BaseboardDevice bb(path.string());
    std::vector<u8> dma_out(256, 0);
    bb_set_offset(bb, 0x0400);
    bb.dma_read(dma_out.data(), static_cast<u32>(dma_out.size()));
    for (std::size_t i = 0; i < dma_out.size(); ++i) CHECK(dma_out[i] == static_cast<u8>(0xF0 ^ i));

    for (u32 i = 0; i < 32768; ++i) {
      const u8 expected = (i >= 0x0400 && i < 0x0500) ? static_cast<u8>(0xF0 ^ (i - 0x0400))
                                                      : static_cast<u8>((i * 13 + 7) & 0xFF);
      CHECK(bb_read_byte(bb, static_cast<u16>(i)) == expected);
    }

    // Rewrite identical bytes and modify a single middle byte; verify surrounding bytes remain intact.
    bb_write_byte(bb, 0x2000, bb_read_byte(bb, 0x2000));
    bb_write_byte(bb, 0x2001, 0x99);
  }
  {
    hw::BaseboardDevice bb(path.string());
    CHECK(bb_read_byte(bb, 0x2000) == static_cast<u8>((0x2000 * 13 + 7) & 0xFF));
    CHECK(bb_read_byte(bb, 0x2001) == 0x99);
    CHECK(bb_read_byte(bb, 0x2002) == static_cast<u8>((0x2002 * 13 + 7) & 0xFF));
  }
}

TEST_CASE("EXI bus: baseboard backup RAM flushes via hardware timer without destruction") {
  const fs::path dir = opengp_test::temp_dir("hardening_exi_bus");
  std::vector<u8> ram(0x1000, 0);
  hw::Hardware hardware(ram.data(), static_cast<u32>(ram.size()));
  auto exi = std::make_unique<hw::ExiBus>(hardware, dir.string(), "GTST");
  hw::ExiBus* bus = exi.get();
  hardware.map(0x6800, 0x0400, std::move(exi));
  hardware.start();

  // Issue EXI channel 0 CS 4 writes for BB_BACKUP_OFFSET_SET(0x0020) + BB_BACKUP_WRITE(0xCC).
  auto exi_cmd = [&](u32 cmd) {
    bus->write(0x00, 4u << 7, 4);                // select CS 4
    bus->write(0x10, cmd, 4);                    // IMM data
    bus->write(0x0C, 0x01u | (1u << 2) | (3u << 4), 4);  // TSTART, write, 4 bytes
    bus->write(0x0C, 0x01u | (0u << 2) | (0u << 4), 4);  // TSTART, read, 1 byte
    bus->write(0x00, 0, 4);                      // deselect
  };
  exi_cmd(0x01002000u);
  exi_cmd(0x02CC0000u);

  // Wait briefly for the scheduled timer flush while ExiBus is still alive.
  const fs::path backup_file = dir / "tribackup_GTST.bin";
  bool persisted = false;
  for (int attempt = 0; attempt < 50; ++attempt) {
    std::ifstream f(backup_file, std::ios::binary);
    const std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() >= 0x21 && static_cast<u8>(data[0x20]) == 0xCC) {
      persisted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(persisted);
  hardware.stop();
}
