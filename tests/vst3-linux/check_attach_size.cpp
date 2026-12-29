// A plugin may take another size in set_parent(), when it learns the scale of the screen the
// host's window is on. The host is told, unless it has chosen the size itself.

#include "host.h"

using namespace Steinberg;

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  linuxhost::RunLoop runLoop;
  linuxhost::Frame frame(runLoop);
  auto &fixture = *plugin.fixture;
  bool rescales{true};
  int sizesSet{0};
  fixture.onGui = [&](const std::string &call)
  {
    if (call == "set_size") ++sizesSet;
    if (call != "set_parent" || !rescales) return;
    fixture.width = 600;
    fixture.height = 450;
  };

  int requests{0};
  tresult answer{kResultOk};
  frame.onResizeView = [&](IPlugView *view, ViewRect *size)
  {
    ++requests;
    CHECK(size->getWidth() == 600 && size->getHeight() == 450);
    // as the SDK's editorhost: a view that already has the size is not resized
    ViewRect current;
    CHECK(view->getSize(&current) == kResultOk);
    CHECK(current.getWidth() == 400 && current.getHeight() == 300);
    if (answer == kResultOk) view->onSize(size);
    return answer;
  };

  const auto open = [&]
  {
    fixture.width = 400;
    fixture.height = 300;
    auto *view = plugin.createView();
    view->setFrame(&frame);
    ViewRect size;
    CHECK(view->getSize(&size) == kResultOk);
    return view;
  };
  const auto close = [](IPlugView *view)
  {
    view->removed();
    view->setFrame(nullptr);
    view->release();
  };

  auto *view = open();
  CHECK(view->attached(nullptr, kPlatformTypeX11EmbedWindowID) == kResultOk);
  CHECK(requests == 1);
  CHECK(fixture.width == 600 && fixture.height == 450);
  close(view);

  // refused: the plugin keeps the size it took
  answer = kResultFalse;
  view = open();
  view->attached(nullptr, kPlatformTypeX11EmbedWindowID);
  CHECK(requests == 2);
  CHECK(fixture.width == 600 && fixture.height == 450);
  close(view);

  // the host has chosen a size before the view is attached
  view = open();
  ViewRect chosen(0, 0, 500, 350);
  view->onSize(&chosen);
  view->attached(nullptr, kPlatformTypeX11EmbedWindowID);
  CHECK(requests == 2);
  CHECK(fixture.width == 500 && fixture.height == 350);
  close(view);

  // the plugin keeps its size, and gets it set as ever
  rescales = false;
  sizesSet = 0;
  view = open();
  view->attached(nullptr, kPlatformTypeX11EmbedWindowID);
  CHECK(requests == 2);
  CHECK(sizesSet == 1);
  CHECK(fixture.width == 400 && fixture.height == 300);
  close(view);
  return failures;
}
