// A host may hand a frame to a view and release the view without ever asking for its size, so
// that no gui is created. The wrapper has registered its idle timer by then, and must take it
// back, together with the reference to the run loop.

#include "host.h"

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  linuxhost::RunLoop runLoop;
  linuxhost::Frame frame(runLoop);

  auto *view = plugin.createView();
  view->setFrame(&frame);
  CHECK(runLoop.handlers() == 1);
  view->release();

  CHECK(runLoop.handlers() == 0);
  CHECK(runLoop.references == 0);
  return failures;
}
