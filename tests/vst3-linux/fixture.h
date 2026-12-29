#pragma once

// What the checks and the fixture plugin share. The plugin keeps one of these, and a check
// gets at it through vst3_linux_fixture(). One instance is alive at a time.

#include <clap/clap.h>
#include <functional>
#include <string>

struct Fixture
{
  const clap_host_t *host{nullptr};
  bool alive{false};  // between the plugin's init() and destroy()
  uint32_t width{400}, height{300};

  std::function<void(const std::string &call)> onGui;  // every call into the gui, by its name
  std::function<void(clap_id timer)> onTimer;
  std::function<void(int fd, clap_posix_fd_flags_t flags)> onFd;

  template <typename T>
  const T *hostExtension(const char *id) const
  {
    return static_cast<const T *>(host->get_extension(host, id));
  }
};
