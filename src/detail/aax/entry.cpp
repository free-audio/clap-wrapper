// AAX entry points - the base AAX SDK library we've built is missing the AAX_Init.cpp by purpose.
//
// this defines the DLL entry point that is actually provided by the AAX SDK in the AAX_Init.cpp
// We need some hooks in there, so we redefine the function names to avoid symbol collisions and
// provide our own versions, but can include the init code from the SDK

// ---------------8<-----------------
// step one: define our function declarations so the actual symbols of the SDK are different and can be replaced
#include "AAX.h"

#define AAXStartup AAXStartup_Base
#define AAXShutdown AAXShutdown_Base
#define AAXRegisterPlugin AAXRegisterPlugin_Base

#include "AAXLibrary/source/AAX_Init.cpp"

#undef AAXRegisterPlugin
#undef AAXShutdown
#undef AAXStartup
// ---------------8<-----------------
#include "factory.h"

// step 2: now we can hook in and locate the CLAP library and its entry point

namespace
{
// from a successful AAXStartup until AAXShutdown
bool gStarted = false;
}  // namespace

AAX_Result AAXRegisterPlugin(IACFUnknown *pUnkHost, IACFPluginDefinition **ppPluginDefinition)
{
  auto result = AAXRegisterPlugin_Base(pUnkHost, ppPluginDefinition);
  // Registration comes without AAXStartup and AAXShutdown, and the host may unload the
  // module right after it: the CLAP loaded to describe the plugins is deinit()ed now.
  if (!gStarted) CLAPAAX::release_clap();
  return result;
}

AAX_Result AAXStartup(IACFUnknown *pUnkHost)
{
  // load our clap or return error
  LOGINFO(os::getBinaryName());
  auto factory = CLAPAAX::guarantee_clap();
  if (!factory)
  {
    LOGINFO("CLAP as AAX: plugin not found");

    return AAX_ERROR_NO_COMPONENTS;
  }
  LOGINFO("CLAP as AAX: plugin found");
  auto result = AAXStartup_Base(pUnkHost);
  if (result == AAX_SUCCESS && !gStarted)
  {
    gStarted = true;
#ifdef WIN32
    // the helper window behind the plugins' idle and timer callbacks: created on the host's
    // thread here, not in DllMain under the loader lock and on whichever thread loads us
    os::init();
#endif
  }
  return result;
}

AAX_Result AAXShutdown(IACFUnknown *pUnkHost)
{
  auto result = AAXShutdown_Base(pUnkHost);
  // unload our clap while the module is still loaded: plugins join their worker threads in
  // deinit(). A later AAXStartup creates it anew.
  CLAPAAX::release_clap();
#ifdef WIN32
  if (gStarted) os::terminate();
#endif
  gStarted = false;
  return result;
}

#ifdef WIN32
// ------------------------------------------------------------------------------------------------
// on Windows, we pass the iInstance; the minimal os layer is set up in AAXStartup
// in a combined plugin that exports all flavors sametime, this needs to be refactored and abstracted

#include "detail/os/osutil_windows.h"

HINSTANCE ghInst = 0;

extern "C" BOOL WINAPI DllMain(HINSTANCE iInstance, DWORD iSelector, LPVOID iReserved)
{
  try
  {
    if (iSelector == DLL_PROCESS_ATTACH)
    {
      std::string ll("DllMain PROCESS_ATTACH: ");
      ll += os::getPluginPath().string();
      OutputDebugStringA(ll.c_str());
      ghInst = iInstance;
    }
    if (iSelector == DLL_PROCESS_DETACH)
    {
      std::string ll("DllMain PROCESS_DETACH: ");
      ll += os::getPluginPath().string();
      OutputDebugStringA(ll.c_str());
    }
  }
  catch (std::exception &e)
  {
    std::string ll("Exception occured in DllMain: ");
    ll += e.what();
    OutputDebugStringA(ll.c_str());
    return false;
  }

  return true;
}
// ------------------------------------------------------------------------------------------------
#endif
