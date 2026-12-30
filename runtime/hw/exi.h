// SPDX-License-Identifier: GPL-3.0-or-later
//
// Expansion interface (0xCC006800): three serial channels, each with up to
// three chip-selected devices. On the Triforce:
//   channel 0, CS 1: memory card slot A (empty)
//   channel 0, CS 2: IPL chip (boot ROM, RTC, SRAM, UART)
//   channel 0, CS 4: AM-Baseboard (serial port 1): backup memory
//   channel 1, CS 1: memory card slot B (empty)
// Based on Dolphin's EXI_Channel.cpp, EXI_DeviceIPL.cpp and
// EXI_DeviceBaseboard.cpp (Copyright Dolphin Emulator Project, GPL-2.0-or-later).
#pragma once

#include <array>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "hw/hardware.h"

namespace hw {

class ExiDevice {
 public:
  virtual ~ExiDevice() = default;
  virtual bool present() const { return true; }
  virtual void set_cs(bool) {}
  virtual void transfer_byte(u8& byte) = 0;
  virtual bool interrupt() { return false; }
  // Immediate transfers move up to 4 bytes, most significant first.
  virtual void imm_write(u32 data, u32 size);
  virtual u32 imm_read(u32 size);
  virtual void dma_write(u8* src, u32 size);  // memory -> device
  virtual void dma_read(u8* dst, u32 size);   // device -> memory
};

// The IPL chip: RTC, SRAM (64 bytes of settings) and the debug UART.
class IplDevice : public ExiDevice {
 public:
  // The boot ROM holds the system fonts: from `user_dir`/IPL.bin (a dump) if
  // present, else free replacements.
  explicit IplDevice(const std::string& user_dir);
  void set_cs(bool selected) override;
  void transfer_byte(u8& byte) override;

  // The UART's text waiting for the end of its line (for tests). A line is
  // printed at most kMaxUartLine characters at a time.
  static constexpr std::size_t kMaxUartLine = 4096;
  std::size_t uart_pending() const { return uart_line_.size(); }

 private:
  std::vector<u8> rom_;
  std::array<u8, 0x44> sram_{};  // RTC (4 bytes) + 64 bytes of settings
  u32 command_ = 0;
  u32 command_bytes_ = 0;
  u32 cursor_ = 0;
  std::string uart_line_;
};

// The Triforce AM-Baseboard's EXI side: a backup memory store (kept in a file).
class BaseboardDevice : public ExiDevice {
 public:
  explicit BaseboardDevice(std::string backup_path, std::function<void()> on_dirty = {});
  ~BaseboardDevice() override;
  void set_cs(bool selected) override;
  void transfer_byte(u8& byte) override;
  void imm_write(u32 data, u32 size) override;
  u32 imm_read(u32 size) override;
  bool interrupt() override;
  void dma_write(u8* src, u32 size) override;
  void dma_read(u8* dst, u32 size) override;
  // Flushes any buffered backup RAM writes to disk in a single bulk write.
  void flush_backup();
  // Raised by the media board when a command completes (`flag`: which one).
  void generate_interrupt(u32 flag) {
    interrupt_set_ = true;
    irq_timer_ = 0;
    irq_status_ = flag;
  }

 private:
  void backup_failed();
  void write_backup(u32 offset, const u8* src, u32 size);
  void write_backup_byte(u32 offset, u8 value);

  std::string backup_path_;
  std::function<void()> on_dirty_;
  bool backup_warned_ = false;
  std::FILE* backup_ = nullptr;
  std::vector<u8> backup_ram_;
  std::size_t dirty_begin_ = 0;
  std::size_t dirty_end_ = 0;
  std::array<u8, 4> command_{};
  u32 position_ = 0;
  u32 backup_offset_ = 0;
  bool interrupt_set_ = false;
  u32 irq_timer_ = 0;
  u32 irq_status_ = 0;
};

class ExiBus : public Device {
 public:
  ExiBus(Hardware& hw, const std::string& user_dir, const std::string& game_id);
  ~ExiBus() override;
  u32 read(u32 offset, u32 size) override;
  void write(u32 offset, u32 value, u32 size) override;
  const char* name() const override { return "EXI"; }
  // Raises the baseboard's interrupt (media board command completion).
  void baseboard_interrupt(u32 flag);
  void flush_backup();

 private:
  struct Channel {
    u32 status = 0;
    u32 dma_address = 0;
    u32 dma_length = 0;
    u32 control = 0;
    u32 imm_data = 0;
    std::array<std::unique_ptr<ExiDevice>, 3> devices;  // CS 1, 2, 4
    ExiDevice* selected() const;
  };
  bool causing_interrupt(int index);
  void update_interrupts();
  void schedule_backup_flush();

  std::array<Channel, 3> channels_;
  Hardware::EventId flush_event_ = 0;
  int log_remaining_ = 0;  // OPENGP_LOG_EXI=<n>: log the first n transfers
};

}  // namespace hw
