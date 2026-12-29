// While no run loop is attached the wrapper's own thread stands in for the main thread and
// fires the plugin's timers. No call into the gui may run beside one.

#include "host.h"

#include <pluginterfaces/gui/iplugviewcontentscalesupport.h>

#include <atomic>
#include <chrono>
#include <thread>

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  std::atomic<bool> inTimer{false};
  std::string overlaps;
  plugin.fixture->onTimer = [&](clap_id)
  {
    inTimer = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    inTimer = false;
  };
  plugin.fixture->onGui = [&](const std::string &call)
  {
    if (inTimer) overlaps += " " + call;
  };

  const auto *timers = plugin.fixture->hostExtension<clap_host_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
  clap_id timer;
  CHECK(timers->register_timer(plugin.fixture->host, 30, &timer));
  auto *view = plugin.createView();
  Steinberg::IPlugViewContentScaleSupport *scale{nullptr};
  view->queryInterface(Steinberg::IPlugViewContentScaleSupport::iid, (void **)&scale);
  plugin.activate();

  Steinberg::ViewRect rect;
  const std::vector<std::function<void()>> calls{
      [&] { view->isPlatformTypeSupported(Steinberg::kPlatformTypeX11EmbedWindowID); },
      [&] { view->getSize(&rect); },
      [&] { scale->setContentScaleFactor(1.f); },
      [&] { view->attached(nullptr, Steinberg::kPlatformTypeX11EmbedWindowID); },
      [&] { view->canResize(); },
      [&] { view->checkSizeConstraint(&rect); },
      [&] { view->onSize(&rect); },
      [&] { view->removed(); },
      [&]
      {
        scale->release();
        view->release();
      }};
  for (const auto &call : calls)
  {
    while (!inTimer) std::this_thread::yield();
    call();
  }
  plugin.deactivate();

  if (!overlaps.empty()) std::fprintf(stderr, "gui calls during on_timer():%s\n", overlaps.c_str());
  CHECK(overlaps.empty());
  return failures;
}
