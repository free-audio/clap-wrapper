// IRunLoop says that an fd is readable and nothing else. The wrapper accepts only what that
// can serve, and reports only what the run loop said.

#include "host.h"

int main(int, char **argv)
{
  linuxhost::Instance plugin(argv[1]);
  const auto *fds =
      plugin.fixture->hostExtension<clap_host_posix_fd_support_t>(CLAP_EXT_POSIX_FD_SUPPORT);
  const auto *host = plugin.fixture->host;
  std::vector<clap_posix_fd_flags_t> events;
  plugin.fixture->onFd = [&](int, clap_posix_fd_flags_t flags) { events.push_back(flags); };

  linuxhost::RunLoop runLoop;
  linuxhost::Frame frame(runLoop);
  auto *view = plugin.createView();
  view->setFrame(&frame);

  // never signalled, so refused
  constexpr int fd = 0;
  CHECK(!fds->register_fd(host, fd, CLAP_POSIX_FD_WRITE));
  CHECK(!fds->register_fd(host, fd, CLAP_POSIX_FD_READ | CLAP_POSIX_FD_WRITE));
  CHECK(!fds->register_fd(host, fd, CLAP_POSIX_FD_ERROR));
  CHECK(runLoop.fds.empty());

  CHECK(fds->register_fd(host, fd, CLAP_POSIX_FD_READ | CLAP_POSIX_FD_ERROR));
  CHECK(!fds->modify_fd(host, fd, CLAP_POSIX_FD_WRITE));
  CHECK(runLoop.fds.size() == 1);

  // readable is not an error
  for (const auto &entry : std::vector<std::pair<Steinberg::Linux::IEventHandler *, int>>(runLoop.fds))
    entry.first->onFDIsSet(entry.second);
  CHECK(events == std::vector<clap_posix_fd_flags_t>{CLAP_POSIX_FD_READ});

  CHECK(fds->unregister_fd(host, fd));
  view->setFrame(nullptr);
  view->release();
  return failures;
}
