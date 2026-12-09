#define NOMINMAX 1
#define WINDOWS_LEAN_AND_MEAN 1

/*
    the windows helper
    
    provides services for all plugin instances regarding Windows
    - global timer object
    - dispatch to UI thread
 
*/

#include <windows.h>
#include "osutil.h"
#include <tchar.h>
#include <filesystem>
#include <vector>
#include "fs.h"

#include <fmt/xchar.h>
#include "osutil_windows.h"

#ifdef CLAP_WRAPPER_BUILD_FOR_VST3
// for VST3 we need to moduleinit callbacks and ghInst
#include "public.sdk/source/main/moduleinit.h"
// from dllmain.cpp of the VST3 SDK
extern HINSTANCE ghInst;
#endif

#ifdef CLAP_WRAPPER_BUILD_FOR_AAX
// for AAX we need the ghInst
extern HINSTANCE ghInst;
#endif

namespace os
{

class WindowsHelper
{
 public:
  void init();
  void terminate();
  void attach(IPlugObject *plugobject);
  void detach(IPlugObject *plugobject);

 private:
  void executeDefered();
  static LRESULT Wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  HWND _msgWin = 0;
  UINT_PTR _timer = 0;
  // set when attach() created the window, which the last detach() then destroys
  bool _createdOnAttach = false;
  std::vector<IPlugObject *> _plugs;
} gWindowsHelper;

void init()
{
  gWindowsHelper.init();
}
void terminate()
{
  gWindowsHelper.terminate();
}

#ifdef CLAP_WRAPPER_BUILD_FOR_VST3
static Steinberg::ModuleInitializer createMessageWindow([] { os::init(); });
static Steinberg::ModuleTerminator dropMessageWindow([] { os::terminate(); });
#endif

fs::path getPluginPath()
{
  HMODULE selfmodule;
  if (GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          (LPCWSTR)getPluginPath, &selfmodule))
  {
    return os::getModulePath(selfmodule);
  }
  return {};
}

std::string getParentFolderName()
{
  fs::path n = getPluginPath();
  if (n.has_parent_path())
  {
    auto p = n.parent_path();
    if (p.has_filename())
    {
      return p.filename().u8string();
    }
  }

  return std::string();
}

std::string getBinaryName()
{
  fs::path n = getPluginPath();
  if (n.has_filename())
  {
    return n.stem().u8string();
  }
  return std::string();
}

LRESULT WindowsHelper::Wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  switch (msg)
  {
    case WM_USER + 1:
      return 1;
      break;
    case WM_TIMER:
      gWindowsHelper.executeDefered();
      return 1;
      break;
    default:
      return ::DefWindowProc(hwnd, msg, wParam, lParam);
  }
}

static std::wstring helperClassName(HINSTANCE hinst)
{
  return fmt::format(L"clapwrapper{}", (void *)hinst);
}

void WindowsHelper::init()
{
  auto className = helperClassName(ghInst);
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.hInstance = ghInst;
  wc.lpfnWndProc = (WNDPROC)&Wndproc;
  wc.lpszClassName = className.c_str();
  RegisterClassExW(&wc);

  _msgWin = CreateWindowExW(0, className.c_str(), NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, 0);
  SetWindowLongW(_msgWin, GWLP_WNDPROC, (LONG_PTR)&Wndproc);
  _timer = SetTimer(_msgWin, 0, 20, NULL);
}

void WindowsHelper::terminate()
{
  if (_msgWin)
  {
    KillTimer(_msgWin, _timer);
    DestroyWindow(_msgWin);
  }
  UnregisterClassW(helperClassName(ghInst).c_str(), ghInst);
  _msgWin = 0;
  _timer = 0;
}

void WindowsHelper::executeDefered()
{
  // By index: an onIdle() may run a modal loop, in which objects attach and detach.
  for (size_t i = 0; i < _plugs.size(); ++i)
  {
    if (auto p = _plugs[i]) p->onIdle();
  }
}

void WindowsHelper::attach(IPlugObject *plugobject)
{
  // A format that did not call init() from its entry point - DllMain is no
  // place to create windows - gets the window here, on the thread that creates
  // its instances, so that the timer belongs to that thread.
  if (!_msgWin)
  {
    init();
    _createdOnAttach = true;
  }
  _plugs.push_back(plugobject);
}

void WindowsHelper::detach(IPlugObject *plugobject)
{
  _plugs.erase(std::remove(_plugs.begin(), _plugs.end(), plugobject), _plugs.end());
  if (_plugs.empty() && _createdOnAttach)
  {
    terminate();
    _createdOnAttach = false;
  }
}

// [UI Thread]
void attach(IPlugObject *plugobject)
{
  gWindowsHelper.attach(plugobject);
}

// [UI Thread]
void detach(IPlugObject *plugobject)
{
  gWindowsHelper.detach(plugobject);
}

uint64_t getTickInMS()
{
  return GetTickCount64();
}
}  // namespace os
