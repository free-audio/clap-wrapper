// The host replaces a view's frame, first from none and then by one with another run loop.

#include "host.h"

#include <atomic>
#include <chrono>
#include <thread>

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  const auto *timers = plugin.fixture->hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
  const auto *fds =
      plugin.fixture->hostExtension<clap_host_posix_fd_support_t>(CLAP_EXT_POSIX_FD_SUPPORT);
  linuxhost::RunLoop first, second;
  linuxhost::Frame firstFrame(first), secondFrame(second);
  auto *view = plugin.createView();

  // until there is a run loop the wrapper's own thread fires the timers, and the callback may
  // register more. The handover walks the same list, so it waits for the callback
  std::atomic<bool> inTimer{false};
  std::atomic<int> overlaps{0};
  plugin.fixture->onTimer = [&](clap_id)
  {
    inTimer = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    inTimer = false;
  };
  first.onRegister = [&]
  {
    if (inTimer) ++overlaps;
  };
  clap_id timer;
  CHECK(timers->register_timer(plugin.fixture->host, 30, &timer));
  CHECK(fds->register_fd(plugin.fixture->host, 0, CLAP_POSIX_FD_READ));
  plugin.activate();
  while (!inTimer) std::this_thread::yield();
  view->setFrame(&firstFrame);
  CHECK(overlaps == 0);
  CHECK(first.timers.size() == 2);  // the wrapper's idle and the plugin's
  CHECK(first.fds.size() == 1);

  view->setFrame(&secondFrame);
  CHECK(first.handlers() == 0);
  CHECK(second.timers.size() == 2);
  CHECK(second.fds.size() == 1);

  view->setFrame(nullptr);
  CHECK(second.handlers() == 0);
  view->release();
  plugin.deactivate();
  return failures;
}
