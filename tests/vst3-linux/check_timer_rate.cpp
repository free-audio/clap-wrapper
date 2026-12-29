// A CLAP timer keeps its period although onIdle() only looks at it every 10 ms.

#include "host.h"

#include <chrono>
#include <thread>

int main(int, char **argv)
{
  using clock = std::chrono::steady_clock;
  linuxhost::Instance plugin(argv[1]);
  std::vector<clock::time_point> fired;
  plugin.fixture->onTimer = [&](clap_id) { fired.push_back(clock::now()); };

  const auto *timers = plugin.fixture->hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
  clap_id id;
  CHECK(timers->register_timer(plugin.fixture->host, 33, &id));
  plugin.activate();
  std::this_thread::sleep_for(std::chrono::seconds(3));
  plugin.deactivate();

  // The time ten ticks take, and the median of that, so that a stall of the machine does not
  // count. Re-armed from the poll that fired it, the timer needs 40 ms and more per tick.
  std::vector<double> periods;
  for (size_t i = 10; i < fired.size(); ++i)
    periods.push_back(std::chrono::duration<double, std::milli>(fired[i] - fired[i - 10]).count() / 10);
  CHECK(!periods.empty());
  if (periods.empty()) return failures;
  std::nth_element(periods.begin(), periods.begin() + periods.size() / 2, periods.end());
  const auto period = periods[periods.size() / 2];
  std::printf("a 33 ms timer fired every %.1f ms\n", period);
  CHECK(period > 32. && period < 36.);
  return failures;
}
