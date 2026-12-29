#include "detail/vst3/timer_schedule.h"

#include <cstdio>

// how often a timer fires in 3.3 s when it is looked at every `poll` ms
static int fires(uint32_t period, uint64_t poll)
{
  uint64_t next = period;
  int count = 0;
  for (uint64_t now = poll; now <= 3300; now += poll) count += Clap::timerDue(next, period, now) ? 1 : 0;
  return count;
}

int main()
{
  int failures = 0;
  const auto check = [&failures](bool ok, const char *what)
  {
    if (ok) return;
    std::fprintf(stderr, "failed: %s\n", what);
    ++failures;
  };

  check(fires(33, 10) == 100, "a 33 ms timer keeps its period when polled every 10 ms");
  check(fires(33, 20) == 100, "a 33 ms timer keeps its period when polled every 20 ms");

  uint64_t next = 33;
  check(Clap::timerDue(next, 33, 1000), "due after a stall");
  check(!Clap::timerDue(next, 33, 1010), "no burst after a stall");
  check(Clap::timerDue(next, 33, 1033), "due one period after a stall");

  next = 0;
  check(!Clap::timerDue(next, 0, 1000), "a free slot is never due");
  return failures;
}
