#include "sylib.h"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct TimerRecord {
  int startLine = 0;
  int stopLine = 0;
  Clock::time_point start;
  long long microseconds = 0;
};

std::vector<TimerRecord>& timers() {
  static std::vector<TimerRecord> records;
  return records;
}

bool& timerRunning() {
  static bool running = false;
  return running;
}

void printTimers() {
  long long total = 0;
  for (std::size_t i = 0; i < timers().size(); ++i) {
    const TimerRecord& timer = timers()[i];
    total += timer.microseconds;
    long long remaining = timer.microseconds;
    long long hours = remaining / 3600000000LL;
    remaining %= 3600000000LL;
    long long minutes = remaining / 60000000LL;
    remaining %= 60000000LL;
    long long seconds = remaining / 1000000LL;
    long long micros = remaining % 1000000LL;
    std::fprintf(stderr, "Timer#%03zu@%04d-%04d: %lldH-%lldM-%lldS-%lldus\n", i + 1,
                 timer.startLine, timer.stopLine, hours, minutes, seconds, micros);
  }
  if (!timers().empty()) {
    long long remaining = total;
    long long hours = remaining / 3600000000LL;
    remaining %= 3600000000LL;
    long long minutes = remaining / 60000000LL;
    remaining %= 60000000LL;
    long long seconds = remaining / 1000000LL;
    long long micros = remaining % 1000000LL;
    std::fprintf(stderr, "\nTOTAL: %lldH-%lldM-%lldS-%lldus\n", hours, minutes, seconds,
                 micros);
  }
}

void registerTimerPrinter() {
  (void)timers();
  static bool registered = [] {
    std::atexit(printTimers);
    return true;
  }();
  (void)registered;
}

}  // namespace

extern "C" int getint(void) {
  int value = 0;
  std::scanf("%d", &value);
  return value;
}

extern "C" int getch(void) {
  return std::getchar();
}

extern "C" float getfloat(void) {
  float value = 0.0F;
  std::scanf("%a", &value);
  return value;
}

extern "C" int getarray(int array[]) {
  int count = 0;
  std::scanf("%d", &count);
  for (int i = 0; i < count; ++i) std::scanf("%d", &array[i]);
  return count;
}

extern "C" int getfarray(float array[]) {
  int count = 0;
  std::scanf("%d", &count);
  for (int i = 0; i < count; ++i) std::scanf("%a", &array[i]);
  return count;
}

extern "C" void putint(int value) {
  std::printf("%d", value);
}

extern "C" void putch(int value) {
  std::putchar(value);
}

extern "C" void putfloat(float value) {
  std::printf("%a", static_cast<double>(value));
}

extern "C" void putarray(int count, const int array[]) {
  std::printf("%d:", count);
  for (int i = 0; i < count; ++i) std::printf(" %d", array[i]);
  std::putchar('\n');
}

extern "C" void putfarray(int count, const float array[]) {
  std::printf("%d:", count);
  for (int i = 0; i < count; ++i) std::printf(" %a", static_cast<double>(array[i]));
  std::putchar('\n');
}

extern "C" void putf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  std::vprintf(format, args);
  va_end(args);
}

// Handwritten assembly provides the strong barrier implementation when a
// persistent parallel region is emitted. LLVM-IR validation executes the
// region's sequential fallback and keeps this weak definition only to satisfy
// the linker.
extern "C" __attribute__((weak)) int __macrohard_parallel_barrier(void) {
  return 0;
}

extern "C" __attribute__((weak)) int __macrohard_atomic_load_i32(
    const int* address) {
  return __atomic_load_n(address, __ATOMIC_ACQUIRE);
}

extern "C" __attribute__((weak)) int __macrohard_atomic_store_release_i32(
    int* address, int value) {
  __atomic_store_n(address, value, __ATOMIC_RELEASE);
  return value;
}

extern "C" __attribute__((weak)) int __macrohard_atomic_or_release_i32(
    int* address, int bits) {
  return __atomic_fetch_or(address, bits, __ATOMIC_RELEASE) | bits;
}

extern "C" void _sysy_starttime(int line) {
  registerTimerPrinter();
  if (timerRunning()) return;
  timers().push_back({line, 0, Clock::now(), 0});
  timerRunning() = true;
}

extern "C" void _sysy_stoptime(int line) {
  if (!timerRunning() || timers().empty()) return;
  TimerRecord& timer = timers().back();
  timer.stopLine = line;
  timer.microseconds =
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - timer.start).count();
  timerRunning() = false;
}
