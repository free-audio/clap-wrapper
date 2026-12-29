// A host should release the view before it terminates the component. When it does not, the gui
// still goes before the plugin, and the late release of the view reaches neither.

#include "host.h"

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  std::vector<std::string> late;
  bool destroyed{false};
  plugin.fixture->onGui = [&](const std::string &call)
  {
    if (!plugin.fixture->alive) late.push_back(call);
    if (call == "destroy") destroyed = true;
  };

  linuxhost::RunLoop runLoop;
  linuxhost::Frame frame(runLoop);
  auto *view = plugin.createView();
  view->setFrame(&frame);
  Steinberg::ViewRect rect;
  CHECK(view->getSize(&rect) == Steinberg::kResultOk);

  plugin.terminate();
  CHECK(destroyed);
  CHECK(runLoop.handlers() == 0);

  view->removed();
  view->release();
  CHECK(late.empty());
  return failures;
}
