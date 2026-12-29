// A plugin may register timers from inside on_timer(). The wrapper's list of timers grows
// under the loop that walks it, which must go on with the timers in the list as it is now.

#include "host.h"

#include <chrono>
#include <thread>

int main(int, char **argv)
{
  using clock = std::chrono::steady_clock;
  linuxhost::Instance plugin(argv[1]);
  const auto *timers = plugin.fixture->hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
  const auto *host = plugin.fixture->host;

  clap_id first, second;
  std::vector<clock::time_point> secondFired;
  bool registered{false};
  plugin.fixture->onTimer = [&](clap_id id)
  {
    if (id == second) secondFired.push_back(clock::now());
    if (id != first || registered) return;
    registered = true;
    clap_id more;
    for (int i = 0; i < 64; ++i) CHECK(timers->register_timer(host, 10000, &more));
  };
  CHECK(timers->register_timer(host, 200, &first));
  CHECK(timers->register_timer(host, 200, &second));
  plugin.activate();
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  plugin.deactivate();

  // re-armed in the list's old storage, the second timer is due again at the next poll
  CHECK(registered);
  CHECK(secondFired.size() >= 2);
  if (secondFired.size() >= 2) CHECK(secondFired[1] - secondFired[0] > std::chrono::milliseconds(50));
  return failures;
}
