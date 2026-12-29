// Runs the standalone given as the argument, and passes when a window on the display has the
// plugin's id for its WM_CLASS.

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

static bool hasWindow(Display *display, const char *wmClass)
{
  Window root, parent, *windows{nullptr};
  unsigned int count{0};
  if (!XQueryTree(display, DefaultRootWindow(display), &root, &parent, &windows, &count)) return false;
  bool found{false};
  for (unsigned int i = 0; i < count; ++i)
  {
    XClassHint hint{};
    if (!XGetClassHint(display, windows[i], &hint)) continue;
    found = found || (!strcmp(hint.res_name, wmClass) && !strcmp(hint.res_class, wmClass));
    XFree(hint.res_name);
    XFree(hint.res_class);
  }
  if (windows) XFree(windows);
  return found;
}

int main(int, char **argv)
{
  auto *display = XOpenDisplay(nullptr);
  if (!display) return 2;
  // a window may go between being listed and being asked
  XSetErrorHandler([](Display *, XErrorEvent *) { return 0; });

  const auto app = fork();
  if (app < 0) return 2;
  if (app == 0)
  {
    execl(argv[1], argv[1], nullptr);
    _exit(127);
  }
  bool found{false}, running{true};
  for (int i = 0; i < 100 && !found && running; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    found = hasWindow(display, "org.free-audio.wm-class-test");
    running = waitpid(app, nullptr, WNOHANG) == 0;
  }
  if (running)
  {
    kill(app, SIGKILL);
    waitpid(app, nullptr, 0);
  }
  XCloseDisplay(display);
  if (!found) std::fprintf(stderr, "no window with the plugin's id for its WM_CLASS\n");
  return found ? 0 : 1;
}
