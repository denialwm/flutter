// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/fml/platform/linux/message_loop_linux.h"

#include <linux/futex.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "flutter/fml/eintr_wrapper.h"
#include "flutter/fml/platform/linux/timerfd.h"

namespace fml {

namespace {

static constexpr int kClockType = CLOCK_MONOTONIC;
static constexpr int64_t kNsecPerSec = 1000000000LL;

bool ShouldUseTimerFd() {
  const char* env = ::getenv("DENIAL_FML_USE_TIMERFD");
  return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

int FutexWaitMonotonic(std::atomic<uint32_t>* addr,
                       uint32_t expected,
                       const struct timespec* abs_timeout) {
  return static_cast<int>(::syscall(
      SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_BITSET_PRIVATE,
      expected, abs_timeout, nullptr, FUTEX_BITSET_MATCH_ANY));
}

void FutexWakeOne(std::atomic<uint32_t>* addr) {
  ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE_PRIVATE, 1,
            nullptr, nullptr, 0);
}

}  // namespace

MessageLoopLinux::MessageLoopLinux() : use_timerfd_(ShouldUseTimerFd()) {
  if (use_timerfd_) {
    epoll_fd_.reset(FML_HANDLE_EINTR(::epoll_create(1 /* unused */)));
    timer_fd_.reset(::timerfd_create(kClockType, TFD_NONBLOCK | TFD_CLOEXEC));
    FML_CHECK(epoll_fd_.is_valid());
    FML_CHECK(timer_fd_.is_valid());
    bool added_source = AddOrRemoveTimerSource(true);
    FML_CHECK(added_source);
  }
}

MessageLoopLinux::~MessageLoopLinux() {
  if (use_timerfd_) {
    bool removed_source = AddOrRemoveTimerSource(false);
    FML_CHECK(removed_source);
  }
}

bool MessageLoopLinux::AddOrRemoveTimerSource(bool add) {
  struct epoll_event event = {};

  event.events = EPOLLIN;
  // The data is just for informational purposes so we know when we were woken
  // by the FD.
  event.data.fd = timer_fd_.get();

  int ctl_result =
      ::epoll_ctl(epoll_fd_.get(), add ? EPOLL_CTL_ADD : EPOLL_CTL_DEL,
                  timer_fd_.get(), &event);
  return ctl_result == 0;
}

// |fml::MessageLoopImpl|
void MessageLoopLinux::Run() {
  if (use_timerfd_) {
    RunTimerFd();
  } else {
    RunFutex();
  }
}

void MessageLoopLinux::RunFutex() {
  running_.store(true, std::memory_order_release);

  while (running_.load(std::memory_order_acquire)) {
    state_.store(kStateAwake, std::memory_order_seq_cst);
    int64_t wake_ns = next_wake_ns_.load(std::memory_order_seq_cst);

    if (wake_ns != kNoWake) {
      const int64_t now_ns =
          fml::TimePoint::Now().ToEpochDelta().ToNanoseconds();
      if (wake_ns <= now_ns) {
        // Clear this deadline only if no newer WakeUp() replaced it.
        next_wake_ns_.compare_exchange_strong(wake_ns, kNoWake,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire);
        RunExpiredTasksNow();
        continue;
      }
    }

    // Publish kStateSleeping before re-checking running_ and next_wake_ns_ so
    // any concurrent WakeUp() either fails this CAS or sees kStateSleeping and
    // issues FUTEX_WAKE_PRIVATE.
    uint32_t expected = kStateAwake;
    if (!state_.compare_exchange_strong(expected, kStateSleeping,
                                        std::memory_order_seq_cst,
                                        std::memory_order_acquire)) {
      continue;
    }

    if (!running_.load(std::memory_order_seq_cst)) {
      state_.store(kStateAwake, std::memory_order_relaxed);
      break;
    }

    const int64_t confirmed_ns = next_wake_ns_.load(std::memory_order_seq_cst);
    if (confirmed_ns != wake_ns) {
      state_.store(kStateAwake, std::memory_order_relaxed);
      continue;
    }

    int rc = 0;
    if (wake_ns == kNoWake) {
      rc = FutexWaitMonotonic(&state_, kStateSleeping, nullptr);
    } else {
      struct timespec abs_ts = {};
      abs_ts.tv_sec = static_cast<time_t>(wake_ns / kNsecPerSec);
      abs_ts.tv_nsec = static_cast<long>(wake_ns % kNsecPerSec);
      rc = FutexWaitMonotonic(&state_, kStateSleeping, &abs_ts);
    }

    if (rc == -1 && errno == ETIMEDOUT) {
      state_.store(kStateAwake, std::memory_order_relaxed);
      int64_t expected_ns = wake_ns;
      next_wake_ns_.compare_exchange_strong(expected_ns, kNoWake,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire);
      RunExpiredTasksNow();
    }
  }
}

void MessageLoopLinux::RunTimerFd() {
  running_.store(true, std::memory_order_release);

  while (running_.load(std::memory_order_acquire)) {
    struct epoll_event event = {};

    int epoll_result = FML_HANDLE_EINTR(
        ::epoll_wait(epoll_fd_.get(), &event, 1, -1 /* timeout */));

    // Errors are fatal.
    if (event.events & (EPOLLERR | EPOLLHUP)) {
      running_.store(false, std::memory_order_release);
      continue;
    }

    // Timeouts are fatal since we specified an infinite timeout already.
    // Likewise, > 1 is not possible since we waited for one result.
    if (epoll_result != 1) {
      running_.store(false, std::memory_order_release);
      continue;
    }

    if (event.data.fd == timer_fd_.get()) {
      OnEventFired();
    }
  }
}

// |fml::MessageLoopImpl|
void MessageLoopLinux::Terminate() {
  running_.store(false, std::memory_order_release);
  WakeUp(fml::TimePoint::Now());
}

// |fml::MessageLoopImpl|
void MessageLoopLinux::WakeUp(fml::TimePoint time_point) {
  if (use_timerfd_) {
    bool result = TimerRearm(timer_fd_.get(), time_point);
    (void)result;
    FML_DCHECK(result);
    return;
  }

  const int64_t wake_ns = time_point.ToEpochDelta().ToNanoseconds();
  next_wake_ns_.store(wake_ns, std::memory_order_release);
  if (state_.exchange(kStateWoken, std::memory_order_seq_cst) ==
      kStateSleeping) {
    FutexWakeOne(&state_);
  }
}

void MessageLoopLinux::OnEventFired() {
  if (TimerDrain(timer_fd_.get())) {
    RunExpiredTasksNow();
  }
}

}  // namespace fml
