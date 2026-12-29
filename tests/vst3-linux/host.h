#pragma once

// A VST3 host small enough to script: it loads the fixture plugin and has run loops and
// frames that only do what a check tells them to.

#include "fixture.h"

#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <pluginterfaces/vst/ivstcomponent.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <functional>
#include <utility>
#include <vector>

inline int failures{0};
#define CHECK(condition)                                                   \
  do                                                                       \
  {                                                                        \
    if (!(condition))                                                      \
    {                                                                      \
      ++failures;                                                          \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
    }                                                                      \
  } while (false)

namespace linuxhost
{
using namespace Steinberg;

// on the stack of the check, which counts the references and never acts on them
template <typename Interface>
struct Counted : Interface
{
  int references{0};
  uint32 PLUGIN_API addRef() override
  {
    return static_cast<uint32>(++references);
  }
  uint32 PLUGIN_API release() override
  {
    return static_cast<uint32>(--references);
  }
  tresult PLUGIN_API queryInterface(const TUID wanted, void **obj) override
  {
    if (!FUnknownPrivate::iidEqual(wanted, Interface::iid) &&
        !FUnknownPrivate::iidEqual(wanted, FUnknown::iid))
    {
      *obj = nullptr;
      return kNoInterface;
    }
    addRef();
    *obj = this;
    return kResultOk;
  }
};

struct RunLoop : Counted<Linux::IRunLoop>
{
  std::vector<std::pair<Linux::ITimerHandler *, Linux::TimerInterval>> timers;
  std::vector<std::pair<Linux::IEventHandler *, Linux::FileDescriptor>> fds;
  std::function<void()> onRegister;

  tresult PLUGIN_API registerEventHandler(Linux::IEventHandler *handler,
                                          Linux::FileDescriptor fd) override
  {
    if (onRegister) onRegister();
    fds.emplace_back(handler, fd);
    return kResultOk;
  }
  tresult PLUGIN_API unregisterEventHandler(Linux::IEventHandler *handler) override
  {
    return remove(fds, handler);
  }
  tresult PLUGIN_API registerTimer(Linux::ITimerHandler *handler, Linux::TimerInterval ms) override
  {
    if (onRegister) onRegister();
    timers.emplace_back(handler, ms);
    return kResultOk;
  }
  tresult PLUGIN_API unregisterTimer(Linux::ITimerHandler *handler) override
  {
    return remove(timers, handler);
  }
  size_t handlers() const
  {
    return timers.size() + fds.size();
  }

 private:
  template <typename List, typename Handler>
  static tresult remove(List &list, Handler *handler)
  {
    const auto it = std::find_if(list.begin(), list.end(),
                                 [&](const auto &entry) { return entry.first == handler; });
    if (it == list.end()) return kResultFalse;
    list.erase(it);
    return kResultOk;
  }
};

struct Frame : Counted<IPlugFrame>
{
  RunLoop &runLoop;
  std::function<tresult(IPlugView *view, ViewRect *size)> onResizeView;

  explicit Frame(RunLoop &r) : runLoop(r)
  {
  }
  tresult PLUGIN_API resizeView(IPlugView *view, ViewRect *size) override
  {
    return onResizeView ? onResizeView(view, size) : kResultOk;
  }
  tresult PLUGIN_API queryInterface(const TUID wanted, void **obj) override
  {
    if (FUnknownPrivate::iidEqual(wanted, Linux::IRunLoop::iid))
      return runLoop.queryInterface(wanted, obj);
    return Counted<IPlugFrame>::queryInterface(wanted, obj);
  }
};

// One instance of the fixture plugin, initialized
struct Instance
{
  Fixture *fixture{nullptr};
  Vst::IComponent *component{nullptr};

  explicit Instance(const char *path)
  {
    module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!module) fail(dlerror());
    const auto entry = symbol<bool (*)(void *)>("ModuleEntry");
    const auto getFactory = symbol<IPluginFactory *(*)()>("GetPluginFactory");
    fixture = symbol<Fixture *(*)()>("vst3_linux_fixture")();
    if (!entry(module)) fail("ModuleEntry");
    PClassInfo info;
    factory = getFactory();
    if (!factory || factory->getClassInfo(0, &info) != kResultOk) fail("no class");
    if (factory->createInstance(info.cid, Vst::IComponent::iid, (void **)&component) != kResultOk)
      fail("createInstance");
    if (component->initialize(nullptr) != kResultOk) fail("initialize");
  }
  ~Instance()
  {
    if (component) terminate();
    factory->release();
    symbol<bool (*)()>("ModuleExit")();
    // not unloaded: the fixture may still hold callbacks of the check
  }
  IPlugView *createView()
  {
    Vst::IEditController *controller{nullptr};
    if (component->queryInterface(Vst::IEditController::iid, (void **)&controller) != kResultOk)
      fail("no controller");
    auto *view = controller->createView(Vst::ViewType::kEditor);
    controller->release();
    if (!view) fail("createView");
    return view;
  }
  // from here on, and while no run loop is attached, the wrapper idles on a thread of its own
  void activate()
  {
    Vst::IAudioProcessor *processor{nullptr};
    if (component->queryInterface(Vst::IAudioProcessor::iid, (void **)&processor) != kResultOk)
      fail("no processor");
    Vst::ProcessSetup setup{Vst::kRealtime, Vst::kSample32, 512, 48000.};
    processor->setupProcessing(setup);
    processor->release();
    if (component->setActive(true) != kResultOk) fail("setActive");
  }
  void deactivate()
  {
    component->setActive(false);
  }
  // and lets go of the component, which nothing else keeps
  void terminate()
  {
    component->terminate();
    component->release();
    component = nullptr;
  }

 private:
  void *module{nullptr};
  IPluginFactory *factory{nullptr};

  template <typename Function>
  Function symbol(const char *name)
  {
    auto *address = dlsym(module, name);
    if (!address) fail(name);
    return reinterpret_cast<Function>(address);
  }
  [[noreturn]] static void fail(const char *what)
  {
    std::fprintf(stderr, "cannot load the fixture: %s\n", what);
    std::exit(2);
  }
};
}  // namespace linuxhost
