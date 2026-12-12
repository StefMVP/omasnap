/** @fileoverview Opt-in, low-overhead launch latency tracing. */
#include "startup-timing.hpp"

#include <QByteArray>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace {
using Clock = std::chrono::steady_clock;

std::atomic<bool> &timingOverrideSet() {
  static std::atomic<bool> set{false};
  return set;
}

std::atomic<bool> &timingOverrideValue() {
  static std::atomic<bool> value{false};
  return value;
}

Clock::time_point &processEntryTime() {
  static Clock::time_point started = Clock::now();
  return started;
}

std::mutex &outputMutex() {
  static std::mutex mutex;
  return mutex;
}

double milliseconds(Clock::duration duration) {
  return std::chrono::duration<double, std::milli>(duration).count();
}

void printTiming(const char *kind, const char *label, Clock::time_point now,
                 Clock::duration duration) {
  std::lock_guard lock(outputMutex());
  std::fprintf(stderr, "OMASNAP_STARTUP +%9.3f ms  %s %-36s %9.3f ms\n",
               milliseconds(now - processEntryTime()), kind, label,
               milliseconds(duration));
  std::fflush(stderr);
}
} // namespace

bool startupTimingEnabled() {
  if (timingOverrideSet().load(std::memory_order_relaxed))
    return timingOverrideValue().load(std::memory_order_relaxed);
  static const bool enabled = [] {
    const QByteArray value = qgetenv("OMASNAP_PROFILE_STARTUP");
    return !value.isEmpty() && value != "0" && value.toLower() != "false";
  }();
  return enabled;
}

void startupTimingReset(bool enabled) {
  std::lock_guard lock(outputMutex());
  processEntryTime() = Clock::now();
  timingOverrideValue().store(enabled, std::memory_order_relaxed);
  timingOverrideSet().store(true, std::memory_order_relaxed);
}

void startupTimingMark(const char *label) {
  if (!startupTimingEnabled())
    return;
  static_cast<void>(processEntryTime());
  const Clock::time_point now = Clock::now();
  printTiming("MARK", label, now, Clock::duration::zero());
}

StartupTimingScope::StartupTimingScope(const char *label)
    : label_(label), enabled_(startupTimingEnabled()) {
  if (enabled_) {
    static_cast<void>(processEntryTime());
    started_ = Clock::now();
  }
}

StartupTimingScope::~StartupTimingScope() {
  if (!enabled_)
    return;
  const Clock::time_point now = Clock::now();
  printTiming("DONE", label_, now, now - started_);
}
