// SPDX-License-Identifier: GPL-3.0-or-later

#include "os/threads.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>

#include "os/crash.h"
#include "os/thread_priority.h"
#include "ppc/dispatch.h"
#include "ppc/hooks.h"
#include "ppc/memory.h"
#include "ppc/ops.h"

namespace os {

namespace {

// The SDK's OSContext layout, as the games' own code uses it (offsets only).
constexpr u32 CTX_GPR = 0x000;
constexpr u32 CTX_CR = 0x080;
constexpr u32 CTX_LR = 0x084;
constexpr u32 CTX_CTR = 0x088;
constexpr u32 CTX_XER = 0x08C;
constexpr u32 CTX_FPR = 0x090;
constexpr u32 CTX_FPSCR = 0x194;
constexpr u32 CTX_SRR0 = 0x198;
constexpr u32 CTX_SRR1 = 0x19C;
constexpr u32 CTX_STATE = 0x1A2;  // u16
constexpr u32 CTX_GQR = 0x1A4;
constexpr u32 CTX_PSF = 0x1C8;
constexpr u16 CTX_STATE_FPSAVED = 0x1;
constexpr u16 CTX_STATE_EXC = 0x2;

// OSThread: the context is its first member; state is a u16 at 0x2C8.
constexpr u32 THREAD_STATE = 0x2C8;
constexpr u16 THREAD_STATE_MORIBUND = 8;

// Low-memory OS globals.
constexpr u32 OS_CURRENT_CONTEXT = 0x800000D4;
constexpr u32 OS_EXCEPTION_TABLE = 0x80003000;

constexpr u32 MSR_EE = 0x8000;

thread_local HostThread* t_self = nullptr;

// Processor-wide state that is not per-thread: SPRs other than the GQRs
// (which the SDK saves per context) and the exception save registers.
void copy_global_state(const ppc::Context& from, ppc::Context& to) {
  static_assert(ppc::spr::SRR0 == 26);
  static_assert(ppc::spr::SRR1 == 27);
  static_assert(ppc::spr::GQR0 == 912);
  static_assert(ppc::spr::GQR0 + 7 == 919);
  static_assert(std::extent_v<decltype(ppc::Context::spr)> == 1024);
  static_assert(std::extent_v<decltype(ppc::Context::sr)> == 16);

  std::memcpy(&to.spr[0], &from.spr[0], 26 * sizeof(u32));
  std::memcpy(&to.spr[28], &from.spr[28], (912 - 28) * sizeof(u32));
  std::memcpy(&to.spr[920], &from.spr[920], (1024 - 920) * sizeof(u32));
  std::memcpy(to.sr, from.sr, sizeof(to.sr));
}

// Per-thread state saved and restored in place across an exception handler.
// Every member of ppc::Context before `sr` is per-thread; `sr` and `spr`
// (except GQR0..GQR7, SRR0, SRR1) are processor-wide and stay untouched so
// handler or cross-thread global mutations persist without copying ~18 KB.
struct SavedThreadState {
  static constexpr std::size_t kPrefixBytes = offsetof(ppc::Context, sr);
  static_assert(std::is_trivially_copyable_v<ppc::Context>);
  static_assert(std::is_standard_layout_v<ppc::Context>);
  static_assert(offsetof(ppc::Context, gpr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, fpr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, cr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, lr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, ctr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, xer_so) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, xer_ov) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, xer_ca) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, xer_bc) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, fpscr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, msr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, pc) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, reserve_addr) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, reserve) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, exception_return) < kPrefixBytes);
  static_assert(offsetof(ppc::Context, sr) + sizeof(ppc::Context::sr) == offsetof(ppc::Context, spr),
                "ppc::Context layout changed: classify any field between sr and spr");
  static_assert(offsetof(ppc::Context, spr) + sizeof(ppc::Context::spr) == sizeof(ppc::Context),
                "ppc::Context layout changed: classify any field after spr");

  alignas(ppc::Context) u8 prefix[kPrefixBytes];
  u32 gqr[8];
  u32 srr0;
  u32 srr1;

  void save(const ppc::Context& ctx) {
    std::memcpy(prefix, &ctx, kPrefixBytes);
    std::memcpy(gqr, &ctx.spr[ppc::spr::GQR0], sizeof(gqr));
    srr0 = ctx.spr[ppc::spr::SRR0];
    srr1 = ctx.spr[ppc::spr::SRR1];
  }

  void restore(ppc::Context& ctx) const {
    std::memcpy(static_cast<void*>(&ctx), prefix, kPrefixBytes);
    std::memcpy(&ctx.spr[ppc::spr::GQR0], gqr, sizeof(gqr));
    ctx.spr[ppc::spr::SRR0] = srr0;
    ctx.spr[ppc::spr::SRR1] = srr1;
  }
};

}  // namespace

struct HostThread {
  int id = 0;
  ppc::Context* ctx = nullptr;             // registers while this thread runs guest code
  std::unique_ptr<ppc::Context> storage;  // owned context for spawned threads
  std::condition_variable cv;              // wakes only this thread on hand-off or retirement
  std::thread worker;                      // empty for the main thread (id == 0)
  u32 saved_ctx = 0;                       // context last passed to OSSaveContext
  bool in_interrupt = false;
  u32 interrupt_ctx = 0;
  bool exit_requested = false;
  std::atomic<bool> finished{false};
};

ThreadManager* g_threads = nullptr;

ThreadManager::ThreadManager(hw::Hardware& hw, u8* base) : hw_(hw), base_(base) { g_threads = this; }

ThreadManager::~ThreadManager() {
  {
    std::lock_guard lock(mutex_);
    for (auto& t : threads_) {
      t->exit_requested = true;
      t->cv.notify_one();
    }
  }
  for (auto& t : threads_) {
    if (t->worker.joinable() && t->worker.get_id() != std::this_thread::get_id()) t->worker.join();
  }
  if (g_threads == this) g_threads = nullptr;
}

u32 ThreadManager::read32(u32 addr) const { return ppc::load_be<u32>(base_ + addr); }
void ThreadManager::write32(u32 addr, u32 value) { ppc::store_be<u32>(base_ + addr, value); }

void ThreadManager::run(ppc::Context& ctx, u32 entry) {
  auto main = std::make_unique<HostThread>();
  HostThread* main_raw = main.get();
  main->id = 0;
  main->ctx = &ctx;
  t_self = main_raw;
  {
    std::lock_guard lock(mutex_);
    running_ = main_raw;
  }
  threads_.push_back(std::move(main));
  thread_count_.store(static_cast<int>(threads_.size()), std::memory_order_relaxed);

  struct SelfGuard {
    ~SelfGuard() { t_self = nullptr; }
  } self_guard;

  ppc::g_hooks.service_interrupts = [](ppc::Context& c, u8*) {
    if (g_threads) g_threads->service_interrupts(c);
  };
  ppc::g_hooks.msr_changed = [](ppc::Context& c, u8*, u32 old_msr) {
    if (g_threads && !(old_msr & MSR_EE) && (c.msr & MSR_EE) &&
        ppc::g_interrupt_pending.load(std::memory_order_acquire))
      g_threads->service_interrupts(c);
  };

  try {
    ppc::call(ctx, base_, entry);
  } catch (ThreadExit&) {
    // The first guest thread exited; the others keep running on their own
    // host threads. Keep this one parked.
    std::unique_lock lock(mutex_);
    main_raw->cv.wait(lock, [] { return false; });
  }
}

void ThreadManager::on_save_context(ppc::Context&, u32 context) {
  if (t_self) t_self->saved_ctx = context;
}

void ThreadManager::idle(ppc::Context& ctx) {
  // The loop's back-edge takes interrupts too, and jumps straight back here:
  // if one was taken since the last call, let the loop look at the run queue
  // before waiting again. Otherwise a thread readied by a retrace would wait
  // for the next interrupt (up to a few milliseconds) before running.
  const u64 delivered = exceptions_delivered_.load(std::memory_order_relaxed);
  if (delivered == idle_seen_) {
    ++idle_waits_;
    const auto start = std::chrono::steady_clock::now();
    hw_.wait_for_interrupt(4);
    idle_ns_.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - start)
                                            .count()),
                       std::memory_order_relaxed);
    service_interrupts(ctx);
  }
  idle_seen_ = exceptions_delivered_.load(std::memory_order_relaxed);
}

const ppc::Context* ThreadManager::running_context(int* id) {
  std::lock_guard lock(mutex_);
  if (id) *id = running_ ? running_->id : -1;
  return running_ ? running_->ctx : nullptr;
}

void ThreadManager::load_context(ppc::Context& ctx, u32 target) {
  HostThread* self = t_self;
  // Like the real OSLoadContext, clear the "saved by an exception" flag.
  const u16 state = ppc::load_be<u16>(base_ + target + CTX_STATE);
  ppc::store_be<u16>(base_ + target + CTX_STATE, static_cast<u16>(state & ~CTX_STATE_EXC));

  // Returning from an exception to the interrupted context, or resuming
  // ourselves: just return to the caller.
  if (self->in_interrupt && target == self->interrupt_ctx) {
    // The recompiled caller returns straight back to deliver() (see
    // Context::exception_return); the interpreter would carry on.
    ctx.exception_return = true;
    return;
  }
  const u32 me = self->in_interrupt ? self->interrupt_ctx : self->saved_ctx;
  if (target == me) return;

  // Find the host thread that owns `target`.
  HostThread* next = nullptr;
  if (auto it = owners_.find(target); it != owners_.end()) {
    const Owner owner = it->second;
    owners_.erase(it);
    const bool unchanged = read32(target + CTX_SRR0) == owner.srr0 && read32(target + CTX_GPR + 4) == owner.sp;
    if (owner.thread != self && unchanged) {
      next = owner.thread;
    } else if (owner.thread != self) {
      std::lock_guard lock(mutex_);  // the context was re-created: retire its old host thread
      owner.thread->exit_requested = true;
      owner.thread->cv.notify_one();
    }
  }

  // Remember how to resume this thread, unless its guest thread is exiting.
  const bool exiting = me != 0 && ppc::load_be<u16>(base_ + me + THREAD_STATE) == THREAD_STATE_MORIBUND;
  if (me == 0) std::fprintf(stderr, "[os] warning: switching away from a thread with no saved context\n");
  if (me != 0 && !exiting) owners_[me] = Owner{self, read32(me + CTX_SRR0), read32(me + CTX_GPR + 4)};

  if (!next) next = spawn(ctx, target);
  hand_off(self, next, exiting);
  if (exiting) throw ThreadExit{};
  // Resumed: someone loaded our context. Inside an exception handler that
  // is the interrupted context, so go back to the interrupted code.
  if (self->in_interrupt) throw ExceptionReturn{};
}

void ThreadManager::hand_off(HostThread* self, HostThread* next, bool self_exits) {
  std::unique_lock lock(mutex_);
  copy_global_state(*self->ctx, *next->ctx);
  running_ = next;
  next->cv.notify_one();
  if (self_exits) return;
  self->cv.wait(lock, [&] { return running_ == self || self->exit_requested; });
  if (running_ != self) throw ThreadExit{};
}

HostThread* ThreadManager::spawn(ppc::Context& from, u32 context) {
  for (auto& existing : threads_) {
    if (existing->finished.load(std::memory_order_acquire) && existing->worker.joinable()) {
      existing->worker.join();
    }
  }

  auto t = std::make_unique<HostThread>();
  t->id = static_cast<int>(threads_.size());
  t->storage = std::make_unique<ppc::Context>();
  t->ctx = t->storage.get();
  ppc::Context& c = *t->ctx;
  ppc::reset_context(c);
  copy_global_state(from, c);

  // Load the registers OSLoadContext would.
  for (u32 i = 0; i < 32; ++i) c.gpr[i] = read32(context + CTX_GPR + 4 * i);
  c.cr = read32(context + CTX_CR);
  c.lr = read32(context + CTX_LR);
  c.ctr = read32(context + CTX_CTR);
  ppc::set_xer(c, read32(context + CTX_XER));
  if (ppc::load_be<u16>(base_ + context + CTX_STATE) & CTX_STATE_FPSAVED) {
    for (u32 i = 0; i < 32; ++i) {
      c.fpr[i].ps0 = ppc::load_be<u64>(base_ + context + CTX_FPR + 8 * i);
      c.fpr[i].ps1 = ppc::load_be<u64>(base_ + context + CTX_PSF + 8 * i);
    }
    c.fpscr = read32(context + CTX_FPSCR);
  }
  for (u32 i = 0; i < 8; ++i) c.spr[ppc::spr::GQR0 + i] = read32(context + CTX_GQR + 4 * i);
  c.msr = read32(context + CTX_SRR1);
  const u32 entry = read32(context + CTX_SRR0);

  HostThread* raw = t.get();
  threads_.push_back(std::move(t));
  thread_count_.store(static_cast<int>(threads_.size()), std::memory_order_relaxed);
  raw->worker = std::thread([this, raw, entry] { thread_main(raw, entry); });
  return raw;
}

void ThreadManager::thread_main(HostThread* t, u32 entry) {
  set_interactive_thread();
  prepare_thread_for_crashes();
  t_self = t;
  {
    std::unique_lock lock(mutex_);
    t->cv.wait(lock, [&] { return running_ == t || t->exit_requested; });
    if (running_ != t) {
      t->finished.store(true, std::memory_order_release);
      return;
    }
  }
  try {
    ppc::Context& c = *t->ctx;
    const u32 lr = c.lr;  // where the thread function returns to (OSExitThread)
    ppc::call(c, base_, entry);
    ppc::call(c, base_, lr);
    ppc::fatal("guest thread %d returned past its exit routine", t->id);
  } catch (ThreadExit&) {
  }
  t->finished.store(true, std::memory_order_release);
}

void ThreadManager::service_interrupts(ppc::Context& ctx) {
  hw_.wait_while_paused();  // a pause makes interrupts pending, to stop guest code here
  while ((ctx.msr & MSR_EE) && ppc::g_interrupt_pending.load(std::memory_order_acquire)) {
    const hw::Exception e = hw_.take_exception();
    if (e == hw::Exception::None) break;
    deliver(ctx, e);
  }
}

// Emulates the exception vector: save the registers into the current
// OSContext, disable interrupts, and call the SDK's handler for the exception
// with (exception, context). The handler ends in OSLoadContext(context),
// which comes back here (see Context::exception_return and ExceptionReturn);
// then the interrupted registers are restored.
void ThreadManager::deliver(ppc::Context& ctx, hw::Exception e) {
  HostThread* self = t_self;
  const u32 cur = read32(OS_CURRENT_CONTEXT);
  const u32 handler = read32(OS_EXCEPTION_TABLE + 4 * static_cast<u32>(e));
  if (!cur || !handler) return;  // the OS has not installed its handlers yet

  for (u32 i = 0; i < 32; ++i) write32(cur + CTX_GPR + 4 * i, ctx.gpr[i]);
  write32(cur + CTX_CR, ctx.cr);
  write32(cur + CTX_LR, ctx.lr);
  write32(cur + CTX_CTR, ctx.ctr);
  write32(cur + CTX_XER, ppc::get_xer(ctx));
  write32(cur + CTX_SRR0, 0);  // no precise PC in recompiled code
  write32(cur + CTX_SRR1, ctx.msr);
  for (u32 i = 1; i < 8; ++i) write32(cur + CTX_GQR + 4 * i, ctx.spr[ppc::spr::GQR0 + i]);
  const u16 state = ppc::load_be<u16>(base_ + cur + CTX_STATE);
  ppc::store_be<u16>(base_ + cur + CTX_STATE, static_cast<u16>(state | CTX_STATE_EXC));

  SavedThreadState saved;
  saved.save(ctx);
  const u32 saved_msr = ctx.msr;
  const bool prev_in_interrupt = self->in_interrupt;
  const u32 prev_interrupt_ctx = self->interrupt_ctx;
  self->in_interrupt = true;
  self->interrupt_ctx = cur;

  ctx.spr[ppc::spr::SRR0] = 0;
  ctx.spr[ppc::spr::SRR1] = saved_msr;
  ctx.msr &= ~MSR_EE;
  ctx.gpr[3] = static_cast<u32>(e);
  ctx.gpr[4] = cur;
  ctx.lr = 0;
  ++exceptions_delivered_;
  try {
    ppc::call(ctx, base_, handler);
  } catch (ExceptionReturn&) {
    ++exception_returns_;  // resumed after a thread switch inside the handler
  }

  // Restore the interrupted per-thread state, leaving processor-wide SR/SPR
  // changes made during the handler (or by other threads while switched away)
  // in place.
  saved.restore(ctx);
  self->in_interrupt = prev_in_interrupt;
  self->interrupt_ctx = prev_interrupt_ctx;
}

}  // namespace os
