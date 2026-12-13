#include <algorithm>
#include <cstdio>

#include "detail/standalone/windows/windows_standalone.h"

#if CLAP_WRAPPER_STANDALONE_ASIO_NATIVE
#include "detail/standalone/windows/asio_guard.h"
#include "detail/standalone/windows/asio_probe.h"
#endif

int WINAPI wWinMain(HINSTANCE /* hInstance */, HINSTANCE /* hPrevInstance */, PWSTR /* pCmdLine */,
                    int nCmdShow)
{
  auto coUninitialize{wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)};

#if CLAP_WRAPPER_STANDALONE_ASIO_NATIVE
  // a test of an ASIO driver in a child process (asio_probe.h): nothing else of the
  // standalone starts in it
  if (const auto code{freeaudio::clap_wrapper::standalone::asio::mainAsioProbe(
          freeaudio::clap_wrapper::standalone::windows_standalone::getArgs())};
      code >= 0)
    return code;

  // before the plugin loads: what a crash in a driver, or anywhere, leaves for the next launch
  freeaudio::clap_wrapper::standalone::asio::installCrashFilter();
#endif

  // what a link clicked in a browser launched the standalone with
  std::vector<std::string> urls;

  {
    // a windows application has no console of its own: the listing goes where its output
    // was redirected to, else to the console it was started from
    auto args{freeaudio::clap_wrapper::standalone::windows_standalone::getArgs()};
    std::vector<const char *> argv;
    for (const auto &arg : args) argv.push_back(arg.c_str());
    urls =
        freeaudio::clap_wrapper::standalone::ownUrlsInArgs(static_cast<int>(argv.size()), argv.data());
    const auto output{::GetStdHandle(STD_OUTPUT_HANDLE)};
    const bool redirected{output && output != INVALID_HANDLE_VALUE &&
                          ::GetFileType(output) != FILE_TYPE_UNKNOWN};
    if (std::find(args.begin(), args.end(), "--list-audio-devices") != args.end() && !redirected &&
        ::AttachConsole(ATTACH_PARENT_PROCESS))
    {
      FILE *console{nullptr};
      freopen_s(&console, "CONOUT$", "w", stdout);
    }
    if (freeaudio::clap_wrapper::standalone::mainListAudioDevices(static_cast<int>(argv.size()),
                                                                  argv.data()))
      return 0;
  }

  // a launch for a link goes to an instance already running, if there is one, and is done.
  // one without urls starts another instance, as it always has
  if (!urls.empty())
  {
    const auto taken{
        freeaudio::clap_wrapper::standalone::windows_standalone::forwardUrlsToRunningInstance(urls)};
    if (taken == urls.size()) return 0;
    urls.erase(urls.begin(), urls.begin() + static_cast<std::ptrdiff_t>(taken));
  }

  // where later launches hand their urls, from before the plugin is made, so that one
  // during this startup finds it too. the host holds them until the plugin can take them
  freeaudio::clap_wrapper::standalone::windows_standalone::UrlReceiver urlReceiver;
  if (freeaudio::clap_wrapper::standalone::opensUrls() && !urlReceiver.create())
    freeaudio::clap_wrapper::standalone::windows_standalone::log(
        "No url receiver; a link clicked while this runs starts another instance");
  for (const auto &url : urls) freeaudio::clap_wrapper::standalone::getStandaloneHost()->openUrl(url);

  const clap_plugin_entry *entry{nullptr};
#ifdef STATICALLY_LINKED_CLAP_ENTRY
  extern const clap_plugin_entry clap_entry;
  entry = &clap_entry;
#else
  std::string clapName{HOSTED_CLAP_NAME};
  freeaudio::clap_wrapper::standalone::windows_standalone::log("Loading {}", clapName);

  auto lib{Clap::Library()};

  for (const auto &searchPaths : Clap::getValidCLAPSearchPaths())
  {
    auto clapPath{searchPaths / (clapName + ".clap")};

    if (fs::exists(clapPath) && !entry)
    {
      lib.load(clapPath);
      entry = lib._pluginEntry;
    }
  }
#endif

  if (!entry)
  {
    freeaudio::clap_wrapper::standalone::windows_standalone::log("No entry as configured");

    return 3;
  }

  auto args{freeaudio::clap_wrapper::standalone::windows_standalone::getArgs()};

  std::vector<char *> argv;

  for (auto i = 0; i < args.size(); i++)
  {
    argv.emplace_back(args[i].data());
  }

  // Before the plugin is created, so that supports_audio_midi_configuration_screen
  // answers true from init() on. Showing works once the plugin is in its window.
  freeaudio::clap_wrapper::standalone::getStandaloneHost()->onShowSettingsScreen =
      &freeaudio::clap_wrapper::standalone::windows_standalone::showSettingsScreen;

  // the entry's settings and window hints, so that the window is up, at its size and with its
  // splash, while the plugin is made
  freeaudio::clap_wrapper::standalone::mainPrepare(entry, PLUGIN_ID, PLUGIN_INDEX,
                                                   static_cast<int>(argv.size()), argv.data());

  // the asio crash journal, in the settings folder mainPrepare found, before any audio
  // backend is made; and safe audio mode
  freeaudio::clap_wrapper::standalone::windows_standalone::startAsioGuard(args);

  int exitCode{0};
  {
    freeaudio::clap_wrapper::standalone::windows_standalone::Plugin plugin{nCmdShow};

    auto clapPlugin{freeaudio::clap_wrapper::standalone::mainCreatePlugin(
        entry, PLUGIN_ID, PLUGIN_INDEX, static_cast<int>(argv.size()), argv.data())};

    if (!clapPlugin)
    {
      plugin.message.error(
          "Unable to create the plugin. The CLAP was found but did not provide '" PLUGIN_ID "'.");

      // taken down here, while it can still run its WM_DESTROY, which finishes the host
      plugin.hwnd.reset();

      return 4;
    }

    plugin.attach(clapPlugin);

    // Drop our own reference before the scope ends. The wrapper's shutdown runs
    // from WM_DESTROY inside run(), and the CLAP must not outlive it.
    clapPlugin.reset();

    // the plugin and its window are there: the urls this launch brought, and any that
    // came during the startup, go to it now
    freeaudio::clap_wrapper::standalone::getStandaloneHost()->beginUrlDelivery();

    exitCode = freeaudio::clap_wrapper::standalone::windows_standalone::run();
  }

  // the session ended cleanly, as far as the asio journal is concerned
  return freeaudio::clap_wrapper::standalone::windows_standalone::finishAsioSession(exitCode);
}
