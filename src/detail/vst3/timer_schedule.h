#pragma once

#include <cstdint>

namespace Clap
{
// Whether a timer is due at `now`; sets its next deadline if it is. A period of 0 is a free slot.
//
// The next deadline follows from this one and not from `now`: timers are only looked at every
// 10 ms or so, and that lateness would be added to every period. Ticks missed in a stall are
// dropped rather than fired in a burst.
inline bool timerDue(uint64_t &nexttick, uint32_t period, uint64_t now)
{
  if (period == 0 || now < nexttick) return false;
  nexttick += period;
  if (nexttick <= now) nexttick = now + period;
  return true;
}
}  // namespace Clap
