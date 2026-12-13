/*
 * The Windows standalone's side of the native ASIO backend: the crash journal opened at
 * launch, what it says put in front of the user, a driver that crashed or hung in this
 * session, safe audio mode, describing a driver chosen in the settings window, and the
 * ASIO Drivers window with Test, Isolate and Allow. Without the native backend, every one
 * of these does nothing.
 *
 * The texts name the driver and the plugin, never anything else.
 */

#include "windows_standalone.h"

#include <commctrl.h>

#include <algorithm>
#include <memory>

#if CLAP_WRAPPER_STANDALONE_ASIO_NATIVE
#include "asio_driver.h"
#include "asio_guard.h"
#include "asio_registry.h"
#endif

namespace freeaudio::clap_wrapper::standalone::windows_standalone
{
#if CLAP_WRAPPER_STANDALONE_ASIO_NATIVE
namespace
{
// set by the notice's Restart now: the process starts itself again once it has ended
bool restartAfterQuit{false};

struct DialogButton
{
  int id;
  std::string text;
};

// a task dialog with these buttons; the id of the one pressed. details are behind the
// dialog's own "See details"
int taskDialog(::HWND owner, const std::string &title, const std::string &instruction,
               const std::string &content, const std::string &details,
               const std::vector<DialogButton> &buttons, int defaultButton, ::PCWSTR icon)
{
  const auto wTitle{toUTF16(title)}, wInstruction{toUTF16(instruction)}, wContent{toUTF16(content)},
      wDetails{toUTF16(details)};
  std::vector<std::wstring> texts;
  for (const auto &button : buttons) texts.push_back(toUTF16(button.text));
  std::vector<::TASKDIALOG_BUTTON> items;
  for (size_t i = 0; i < buttons.size(); ++i) items.push_back({buttons[i].id, texts[i].c_str()});

  ::TASKDIALOGCONFIG config{};
  config.cbSize = sizeof(config);
  config.hwndParent = owner;
  config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
  config.pszWindowTitle = wTitle.c_str();
  config.pszMainIcon = icon;
  config.pszMainInstruction = wInstruction.c_str();
  config.pszContent = wContent.empty() ? nullptr : wContent.c_str();
  config.pszExpandedInformation = wDetails.empty() ? nullptr : wDetails.c_str();
  config.cButtons = static_cast<::UINT>(items.size());
  config.pButtons = items.data();
  config.nDefaultButton = defaultButton;

  int pressed{IDCANCEL};
  if (FAILED(::TaskDialogIndirect(&config, &pressed, nullptr, nullptr))) return IDCANCEL;
  return pressed;
}

// what the standalone was doing with the driver, as the dialog says it
std::string doing(asio::Operation operation)
{
  using asio::Operation;
  switch (operation)
  {
    case Operation::Load:
      return "being loaded";
    case Operation::Init:
    case Operation::Start:
      return "starting";
    case Operation::Describe:
      return "being asked for its channels";
    case Operation::SetSampleRate:
      return "changing its sample rate";
    case Operation::CreateBuffers:
      return "preparing its buffers";
    case Operation::Stop:
    case Operation::DisposeBuffers:
      return "stopping";
    case Operation::Release:
      return "being unloaded";
    case Operation::ControlPanel:
      return "showing its control panel";
    case Operation::Streaming:
      return "playing";
    default:
      return "in use";
  }
}

// "X (Vendor, x.dll 1.2.3)"
std::string described(const asio::DriverIdentity &driver)
{
  std::string extra{driver.fingerprint.company};
  auto file{driver.dll};
  if (const auto slash{file.find_last_of("\\/")}; slash != std::string::npos)
    file = file.substr(slash + 1);
  if (!file.empty()) extra += (extra.empty() ? "" : ", ") + file;
  if (!driver.fingerprint.fileVersion.empty()) extra += " " + driver.fingerprint.fileVersion;
  return extra.empty() ? driver.name : driver.name + " (" + extra + ")";
}

std::string detailsOf(asio::Operation operation, uint32_t code, const std::string &module,
                      const std::string &dump)
{
  std::string text{"Operation: " + std::string{asio::operationName(operation)}};
  if (code) text += "\nException: " + asio::exceptionName(code);
  if (!module.empty()) text += "\nModule: " + module;
  if (!dump.empty()) text += "\nMinidump: " + dump;
  return text;
}

std::string reasonOf(asio::Operation operation, const std::string &kind)
{
  return (kind == "hang" ? "hung in " : "crashed in ") + std::string{asio::operationName(operation)};
}

/*
 * The ASIO Drivers window: one radio button per driver, its details under them, and the
 * buttons. A task dialog, made again (navigated) after each action, so that the states
 * shown are the new ones.
 */
enum DriverButton
{
  ButtonTest = 1001,
  ButtonIsolate,
  ButtonAllow,
  ButtonUntested,
  FirstRadio = 2000,
};

struct DriversPage
{
  std::vector<AudioDriverEntry> drivers;
  std::vector<std::wstring> radioTexts;
  std::vector<::TASKDIALOG_BUTTON> radios;
  std::vector<std::wstring> buttonTexts;
  std::vector<::TASKDIALOG_BUTTON> buttons;
  std::wstring title, instruction, content;
  ::TASKDIALOGCONFIG config{};
};

struct DriversDialog
{
  StandaloneHost *host{nullptr};
  std::string pluginName;
  ::HWND owner{nullptr};
  size_t selected{0};
  std::string lastResult;
  // the stream was on a driver an action unloaded: opened again when the window closes
  bool reopen{false};
  std::vector<std::unique_ptr<DriversPage>> pages;  // kept while the dialog may show them
};

std::string stateWord(AudioDriverEntry::State state)
{
  switch (state)
  {
    case AudioDriverEntry::State::Works:
      return "works";
    case AudioDriverEntry::State::Isolated:
      return "isolated";
    case AudioDriverEntry::State::NotUsable:
      return "not usable";
    default:
      return "not tested";
  }
}

std::wstring contentOf(const DriversDialog &dialog, const DriversPage &page)
{
  if (page.drivers.empty()) return L"No ASIO driver is installed.";
  const auto &driver{page.drivers[std::min(dialog.selected, page.drivers.size() - 1)]};
  std::string text{driver.vendor.empty() ? driver.name : driver.name + ", " + driver.vendor};
  if (!driver.version.empty()) text += ", version " + driver.version;
  if (!driver.path.empty()) text += "\n" + driver.path;
  text += "\n" + stateWord(driver.state) + ": " + driver.detail;
  if (!dialog.lastResult.empty()) text += "\n\n" + dialog.lastResult;
  return toUTF16(text);
}

void enableButtons(::HWND hwnd, const DriversDialog &dialog, const DriversPage &page)
{
  const bool any{!page.drivers.empty()};
  const auto state{any ? page.drivers[std::min(dialog.selected, page.drivers.size() - 1)].state
                       : AudioDriverEntry::State::NotUsable};
  const bool usable{state != AudioDriverEntry::State::NotUsable};
  const bool isolated{state == AudioDriverEntry::State::Isolated};
  ::SendMessageW(hwnd, TDM_ENABLE_BUTTON, ButtonTest, usable);
  ::SendMessageW(hwnd, TDM_ENABLE_BUTTON, ButtonIsolate, usable && !isolated);
  ::SendMessageW(hwnd, TDM_ENABLE_BUTTON, ButtonAllow, isolated);
  ::SendMessageW(hwnd, TDM_ENABLE_BUTTON, ButtonUntested, isolated);
}

::HRESULT CALLBACK driversCallback(::HWND hwnd, ::UINT notification, ::WPARAM wparam, ::LPARAM,
                                   ::LONG_PTR data);

DriversPage &makePage(DriversDialog &dialog)
{
  auto page{std::make_unique<DriversPage>()};
  page->drivers =
      dialog.host->audioBackend ? dialog.host->audioBackend->drivers() : std::vector<AudioDriverEntry>{};
  if (dialog.selected >= page->drivers.size()) dialog.selected = 0;

  for (const auto &driver : page->drivers)
    page->radioTexts.push_back(toUTF16(driver.name + "  -  " + stateWord(driver.state)));
  for (size_t i = 0; i < page->radioTexts.size(); ++i)
    page->radios.push_back({static_cast<int>(FirstRadio + i), page->radioTexts[i].c_str()});

  page->buttonTexts = {L"Test", L"Isolate", L"Allow", L"Use untested"};
  for (int i = 0; i < 4; ++i) page->buttons.push_back({ButtonTest + i, page->buttonTexts[i].c_str()});

  page->title = toUTF16(dialog.pluginName);
  page->instruction = L"ASIO Drivers";
  page->content = contentOf(dialog, *page);

  auto &config{page->config};
  config.cbSize = sizeof(config);
  config.hwndParent = dialog.owner;
  config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
  config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
  // one width for every page and every driver's details: left to the dialog, it is worked
  // out from each page's text, so the window changed size with each action, and a longer
  // text set on a radio button's click ran past its right border
  config.cxWidth = 320;  // dialog units
  config.pszWindowTitle = page->title.c_str();
  config.pszMainInstruction = page->instruction.c_str();
  config.pszContent = page->content.c_str();
  config.cRadioButtons = static_cast<::UINT>(page->radios.size());
  config.pRadioButtons = page->radios.empty() ? nullptr : page->radios.data();
  config.nDefaultRadioButton = static_cast<int>(FirstRadio + dialog.selected);
  config.cButtons = static_cast<::UINT>(page->buttons.size());
  config.pButtons = page->buttons.data();
  config.nDefaultButton = IDCLOSE;
  config.pfCallback = &driversCallback;
  config.lpCallbackData = reinterpret_cast<::LONG_PTR>(&dialog);

  dialog.pages.push_back(std::move(page));
  return *dialog.pages.back();
}

::HRESULT CALLBACK driversCallback(::HWND hwnd, ::UINT notification, ::WPARAM wparam, ::LPARAM,
                                   ::LONG_PTR data)
{
  auto &dialog{*reinterpret_cast<DriversDialog *>(data)};
  auto &page{*dialog.pages.back()};

  switch (notification)
  {
    case TDN_CREATED:
    case TDN_NAVIGATED:
      enableButtons(hwnd, dialog, page);
      return S_OK;

    case TDN_RADIO_BUTTON_CLICKED:
      dialog.selected = static_cast<size_t>(static_cast<int>(wparam) - FirstRadio);
      dialog.lastResult.clear();
      page.content = contentOf(dialog, page);
      ::SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_CONTENT,
                     reinterpret_cast<::LPARAM>(page.content.c_str()));
      enableButtons(hwnd, dialog, page);
      return S_OK;

    case TDN_BUTTON_CLICKED:
    {
      const auto button{static_cast<int>(wparam)};
      if (button < ButtonTest || button > ButtonUntested || page.drivers.empty()) return S_OK;

      const auto id{page.drivers[std::min(dialog.selected, page.drivers.size() - 1)].id};
      auto *host{dialog.host};
      auto *backend{host->audioBackend.get()};
      if (!backend) return S_FALSE;

      // a test or an isolation unloads the driver: the stream on it is stopped first, here,
      // and opened again when the window closes
      if ((button == ButtonTest || button == ButtonIsolate) && host->audioApiName == "asio" &&
          host->audioOutputDevice == id && host->isAudioRunning())
      {
        host->stopAudioThread();
        host->deactivatePlugin();
        dialog.reopen = true;
      }

      ::HCURSOR previous{::SetCursor(::LoadCursorW(nullptr, IDC_WAIT))};
      switch (button)
      {
        case ButtonTest:
          backend->testDriver(id, dialog.lastResult);
          break;
        case ButtonIsolate:
          backend->setDriverIsolated(id, true);
          dialog.lastResult = id + " is isolated: it is not loaded until it is allowed again.";
          break;
        case ButtonAllow:
          backend->setDriverIsolated(id, false);
          dialog.lastResult = id + " is allowed again; it is tested before its next use.";
          break;
        case ButtonUntested:
          backend->trustDriver(id);
          dialog.lastResult = id + " is used without a test until it changes.";
          break;
        default:
          break;
      }
      ::SetCursor(previous);

      // the states as they are now
      host->refreshDeviceList();
      auto &next{makePage(dialog)};
      ::SendMessageW(hwnd, TDM_NAVIGATE_PAGE, 0, reinterpret_cast<::LPARAM>(&next.config));
      return S_FALSE;  // stays open
    }

    default:
      return S_OK;
  }
}
}  // namespace

void startAsioGuard(const std::vector<std::string> &args)
{
  auto &guard{asio::guard()};

  // Shift held while it starts, or asked for: no asio driver is loaded at launch
  guard.safeMode = std::find(args.begin(), args.end(), "--safe-audio") != args.end() ||
                   (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

  // next to the settings: the plugin's folder, else the standalone's own
  auto *host{getStandaloneHost()};
  std::optional<fs::path> folder{host ? host->settingsFolder : std::nullopt};
  if (!folder) folder = getStandaloneSettingsPath();
  if (!folder) return;
  std::error_code error;
  fs::create_directories(*folder, error);
  guard.open(toUTF8(folder->wstring()));
}

int finishAsioSession(int exitCode)
{
  auto &guard{asio::guard()};
  guard.endSession();

  if (restartAfterQuit)
  {
    wchar_t exe[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, exe, MAX_PATH))
    {
      std::wstring command{L"\"" + std::wstring{exe} + L"\""};
      ::STARTUPINFOW startup{};
      startup.cb = sizeof(startup);
      ::PROCESS_INFORMATION process{};
      if (::CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                           &process))
      {
        ::CloseHandle(process.hThread);
        ::CloseHandle(process.hProcess);
      }
    }
  }

  // a thread stuck in an abandoned driver, or its DLL's detach, must not keep the process
  // from ending: the settings and the journal are written, and nothing else is left to do
  if (guard.anyAbandoned()) ::TerminateProcess(::GetCurrentProcess(), static_cast<::UINT>(exitCode));
  return exitCode;
}

void endAsioSession()
{
  asio::guard().endSession();
}

bool asioFailurePending()
{
  return asio::guard().failurePending();
}

void setAsioOwnerWindow(::HWND hwnd)
{
  asio::setOwnerWindow(hwnd);
}

bool Plugin::keepOffAsio()
{
  auto &guard{asio::guard()};
  const auto &verdict{guard.verdict()};

  // the journal's say is shown whatever this launch opens: a crash while ASIO was only
  // being tried in the settings window counts too
  asioLaunchNotice = verdict.kind != asio::LaunchVerdict::Kind::Nothing;

  if (sah->settings.audioApiName != "asio") return false;

  if (guard.safeMode)
  {
    asioLaunchMessage =
        "Started in safe audio mode: no ASIO driver is loaded. Audio uses the system's default "
        "devices for now; choose ASIO in the Audio/MIDI Settings to use it again.";
    asioKeptOff = true;
    return true;
  }

  // the driver that took the previous session down, or that was in use when it closed
  // unexpectedly twice in a row: not loaded again before the user says
  if (verdict.kind == asio::LaunchVerdict::Kind::DriverFault ||
      verdict.kind == asio::LaunchVerdict::Kind::RepeatedUnexplained)
  {
    asioKeptOff = true;
    return true;
  }

  // the saved driver isolated: never loaded, so the launch takes the defaults
  const auto &saved{sah->settings};
  for (const auto &entry : asio::listDrivers())
  {
    if (entry.name != saved.outputDeviceId && entry.legacyName != saved.outputDeviceName) continue;
    if (guard.standing(entry.name, entry.fingerprint) != asio::DriverList::Standing::Isolated) break;
    asioLaunchMessage = "The ASIO driver " + entry.name +
                        " is isolated and is not loaded. Audio uses the system's default devices "
                        "for now; allow the driver again under ASIO Drivers in the Audio/MIDI "
                        "Settings.";
    asioKeptOff = true;
    return true;
  }
  return false;
}

void Plugin::showAsioNotice(bool thisSession)
{
  if (showingAsioNotice || !sah) return;
  showingAsioNotice = true;

  auto &guard{asio::guard()};
  const auto name{pluginDisplayName(plugin.plugin)};

  if (thisSession)
  {
    if (const auto failure{guard.takeFailure()})
    {
      const auto &driver{failure->driver.name};
      const std::string instruction{failure->kind == "hang"
                                        ? "The ASIO driver " + driver + " stopped responding in " +
                                              asio::operationName(failure->operation) + "."
                                        : "The ASIO driver " + driver + " crashed in " +
                                              asio::operationName(failure->operation) + "."};
      const auto pressed{taskDialog(
          hwnd.get(), name, instruction,
          name + " has stopped using it. Restart " + name + " before using audio again.",
          failure->message + "\n\n" + detailsOf(failure->operation, failure->code, failure->module, {}),
          {{100, "Restart now"}, {101, "Isolate " + driver}, {IDCLOSE, "Close"}}, 100, TD_ERROR_ICON)};
      if (pressed == 100)
      {
        guard.forgetCaught();
        restartAfterQuit = true;
        ::PostMessageW(hwnd.get(), WM_CLOSE, 0, 0);
      }
      else if (pressed == 101)
      {
        guard.isolate(failure->driver, reasonOf(failure->operation, failure->kind), failure->code,
                      failure->operation, failure->module);
        guard.forgetCaught();
        sah->refreshDeviceList();
      }
    }
    showingAsioNotice = false;
    return;
  }

  asioLaunchNotice = false;
  const auto &verdict{guard.verdict()};
  const auto &driver{verdict.driver.name};
  const auto details{detailsOf(verdict.operation, verdict.code, verdict.module, verdict.dumpPath)};

  if (verdict.kind == asio::LaunchVerdict::Kind::DriverFault)
  {
    const std::string instruction{
        verdict.caught
            ? "The ASIO driver " + described(verdict.driver) +
                  (verdict.caughtKind == "hang" ? " stopped responding in the last session, while "
                                                : " crashed in the last session, while ") +
                  doing(verdict.operation) + "."
            : name + " closed unexpectedly while the ASIO driver " + described(verdict.driver) +
                  " was " + doing(verdict.operation) + "."};

    if (verdict.isolated)
    {
      const auto pressed{taskDialog(hwnd.get(), name, instruction,
                                    "It happened twice in a row, so " + driver +
                                        " has been isolated. Audio uses the system's default devices "
                                        "for now.",
                                    details, {{100, "Allow " + driver + " again"}, {IDCLOSE, "Close"}},
                                    IDCLOSE, TD_WARNING_ICON)};
      if (pressed == 100) guard.allow(driver);
    }
    else
    {
      const auto pressed{taskDialog(
          hwnd.get(), name, instruction, "Audio uses the system's default devices for now.", details,
          {{100, "Isolate " + driver}, {101, "Try " + driver + " again"}}, 100, TD_WARNING_ICON)};
      if (pressed == 100)
      {
        guard.isolate(verdict.driver,
                      verdict.caught ? reasonOf(verdict.operation, verdict.caughtKind)
                                     : "closed the standalone while " + doing(verdict.operation),
                      verdict.code, verdict.operation, verdict.module);
      }
      else if (pressed == 101 && asioKeptOff)
      {
        // the saved setup after all, now
        restoreKeptOffAudio();
        asioKeptOff = false;
        sah->applyAudioSettings();
        startAudio();
      }
    }
    sah->refreshDeviceList();
  }
  else if (verdict.kind == asio::LaunchVerdict::Kind::RepeatedUnexplained)
  {
    // nothing points at the driver itself: the user may know what closed it
    const auto pressed{taskDialog(hwnd.get(), name,
                                  name + " closed unexpectedly twice while using the ASIO driver " +
                                      described(verdict.driver) + ".",
                                  "Audio uses the system's default devices for now.", details,
                                  {{100, "Isolate " + driver}, {101, "Keep using " + driver}}, 101,
                                  TD_WARNING_ICON)};
    if (pressed == 100)
    {
      guard.isolate(verdict.driver, "closed the standalone twice in a row", verdict.code,
                    verdict.operation, verdict.module);
    }
    else if (pressed == 101)
    {
      guard.keepUsing(driver);
      if (asioKeptOff)
      {
        restoreKeptOffAudio();
        asioKeptOff = false;
        sah->applyAudioSettings();
        startAudio();
      }
    }
    sah->refreshDeviceList();
  }
  else if (verdict.kind == asio::LaunchVerdict::Kind::MaybeDriver)
  {
    taskDialog(hwnd.get(), name,
               name + " closed unexpectedly while using the ASIO driver " + driver + ".",
               "If it happens again, " + name + " asks before it uses " + driver + " again.", details,
               {{IDOK, "OK"}}, IDOK, TD_INFORMATION_ICON);
  }

  showingAsioNotice = false;
}

bool Plugin::showAsioTrouble(const std::string &text)
{
  auto trouble{asio::guard().takeTrouble(text)};
  if (!trouble || !sah) return false;

  const auto name{pluginDisplayName(plugin.plugin)};
  const auto &driver{trouble->driver.name};
  const bool storm{trouble->kind != asio::DriverTrouble::Kind::NoAudio};
  const bool stopping{trouble->kind == asio::DriverTrouble::Kind::KeepsStopping};

  int pressed{IDCLOSE};
  if (storm)
  {
    // the backend has given the stream up; it stays closed unless the user says
    pressed = taskDialog(
        hwnd.get(), name,
        "The ASIO driver " + driver + (stopping ? " keeps stopping." : " keeps asking to be restarted."),
        name + " has stopped using it for now.", {}, {{100, "Isolate " + driver}, {101, "Try again"}},
        101, TD_WARNING_ICON);
  }
  else
  {
    // the error box's words, with Isolate beside its Close
    auto sentence{text};
    if (!sentence.empty() && sentence.back() != '.' && sentence.back() != '?') sentence += '.';
    pressed = taskDialog(hwnd.get(), name, "Unable to configure audio", sentence, {},
                         {{100, "Isolate " + driver}, {IDCLOSE, "Close"}}, IDCLOSE, TD_ERROR_ICON);
  }

  if (pressed == 101)
  {
    startAudio();
  }
  else if (pressed == 100 && sah->audioBackend)
  {
    // the stream on it closed, and the saved setup kept for the next launch, which then says
    // the driver is isolated; this one runs on the defaults, as a launch would
    sah->stopAudioThread();
    sah->deactivatePlugin();
    sah->reopenPending = false;
    sah->audioBackend->setDriverIsolated(driver, true);
    asio::guard().isolate(trouble->driver,
                          stopping ? "kept stopping"
                          : storm  ? "kept asking to be restarted"
                                   : "delivered no audio",
                          0, asio::Operation::Streaming, {});
    sah->refreshDeviceList();
    if (sah->audioApiName == "asio")
    {
      if (!asioKeptOff)
      {
        sah->captureAudioSettings();
        asioKeptOffAudio = sah->settings;
        asioKeptOff = true;
      }
      applyDefaultAudio();
      startAudio();
    }
  }
  return true;
}

bool Plugin::describeShownDriver(const std::string &id, bool report)
{
  if (id.empty() || !sah || !sah->audioBackend) return true;
  const auto *device{sah->findDevice(id)};
  if (!device || device->described) return true;

  std::string error;
  if (!device->unavailableReason.empty())
  {
    if (report)
      ::MessageBoxW(
          settings.hwnd.get(),
          toUTF16("The ASIO driver " + id + " cannot be used: " + device->unavailableReason).c_str(),
          nullptr, MB_OK | MB_ICONHAND);
    return false;
  }

  // a driver used for the first time is tested in a child process first, which takes a
  // moment: the note says so
  settings.asioNote.setText("Preparing " + id + "; a driver new to " + pluginDisplayName(plugin.plugin) +
                            " is tested first...");
  settings.asioNote.setVisible(true);
  layoutSettings();
  ::UpdateWindow(settings.hwnd.get());
  ::HCURSOR previous{::SetCursor(::LoadCursorW(nullptr, IDC_WAIT))};

  const bool ok{sah->describeAudioDevice(id, error)};

  ::SetCursor(previous);
  refreshAsioNote();
  layoutSettings();
  if (ok || !report) return ok;

  // crashed or hung in its test, and isolated for it: the user may know better
  bool isolatedByTest{false};
  for (const auto &driver : sah->audioBackend->drivers())
  {
    if (driver.id == id && driver.state == AudioDriverEntry::State::Isolated &&
        driver.detail.find("while being tested") != std::string::npos)
      isolatedByTest = true;
  }
  if (isolatedByTest)
  {
    const auto pressed{taskDialog(
        settings.hwnd.get(), pluginDisplayName(plugin.plugin), error,
        "Using it anyway may close " + pluginDisplayName(plugin.plugin) + " the way it closed the test.",
        {}, {{100, "Use it anyway"}, {IDCLOSE, "Close"}}, IDCLOSE, TD_WARNING_ICON)};
    if (pressed == 100 && sah->audioBackend->trustDriver(id))
    {
      sah->refreshDeviceList();
      return describeShownDriver(id, report);
    }
    return false;
  }

  ::MessageBoxW(settings.hwnd.get(), toUTF16(error).c_str(), nullptr, MB_OK | MB_ICONHAND);
  return false;
}

void Plugin::showAsioDrivers()
{
  if (!sah || !sah->audioBackend) return;

  DriversDialog dialog;
  dialog.host = sah;
  dialog.pluginName = pluginDisplayName(plugin.plugin);
  dialog.owner = settings.hwnd.get();
  // the driver the window shows, first
  const auto out{shownOutput()};
  const auto shown{out ? settings.outDevices[*out].id : std::string{}};
  const auto drivers{sah->audioBackend->drivers()};
  for (size_t i = 0; i < drivers.size(); ++i)
  {
    if (drivers[i].id == shown) dialog.selected = i;
  }

  auto &page{makePage(dialog)};
  ::TaskDialogIndirect(&page.config, nullptr, nullptr, nullptr);

  // the window follows the states as they are now, and a stream an action stopped runs again
  sah->refreshDeviceList();
  if (dialog.reopen) startAudio();
  devicesChanged();
}

void Plugin::refreshAsioNote()
{
  const bool safe{asio::guard().safeMode && sah && sah->audioApiName != "asio"};
  settings.asioNote.setText(safe ? "Started in safe audio mode: no ASIO driver was loaded." : "");
  settings.asioNote.setVisible(safe);
}
#else
void startAsioGuard(const std::vector<std::string> &)
{
}

int finishAsioSession(int exitCode)
{
  return exitCode;
}

void endAsioSession()
{
}

bool asioFailurePending()
{
  return false;
}

void setAsioOwnerWindow(::HWND)
{
}

bool Plugin::keepOffAsio()
{
  return false;
}

void Plugin::showAsioNotice(bool)
{
}

bool Plugin::showAsioTrouble(const std::string &)
{
  return false;
}

bool Plugin::describeShownDriver(const std::string &id, bool report)
{
  // a backend that lists its devices undescribed describes one when asked; the others
  // never do
  if (id.empty() || !sah) return true;
  std::string error;
  const bool ok{sah->describeAudioDevice(id, error)};
  if (!ok && report)
    ::MessageBoxW(settings.hwnd.get(), toUTF16(error).c_str(), nullptr, MB_OK | MB_ICONHAND);
  return ok;
}

void Plugin::showAsioDrivers()
{
}

void Plugin::refreshAsioNote()
{
  settings.asioNote.setVisible(false);
}
#endif
}  // namespace freeaudio::clap_wrapper::standalone::windows_standalone
