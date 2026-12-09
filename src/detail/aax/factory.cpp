#include "factory.h"

#include "AAX.h"
#include "AAX_IEffectDescriptor.h"

namespace CLAPAAX
{
namespace
{
// Created on first use, not at static initialisation: in a binary that carries its own
// clap_entry the constructor runs the plugin's init() and factory, which must not happen
// under the Windows loader lock or as a dyld initializer.
//
// Never destroyed by a static destructor - see the note in wrapasvst3_entry.cpp: at
// process exit the hosted .clap is finalized before this binary, so calling
// clap_entry.deinit() from a static destructor aborts the host.
Clap::Library *gClapLibrary = nullptr;

// Whether this binary exports clap_entry itself. The constructor takes _pluginEntry from
// that export even when its init() fails, so this is known before anything else is loaded.
bool gOwnEntry = false;

Clap::Library &clapLibrary()
{
  if (!gClapLibrary)
  {
    gClapLibrary = new Clap::Library();
    gOwnEntry = gClapLibrary->_pluginEntry != nullptr;
  }
  return *gClapLibrary;
}
}  // namespace

bool findPlugin(Clap::Library &lib, const std::string &pluginfilename)
{
  auto parentfolder = os::getParentFolderName();
  auto paths = Clap::getValidCLAPSearchPaths();

  // Strategy 1: look for a clap with the same name as this binary
  for (auto &i : paths)
  {
    if (!fs::exists(i)) continue;
    // try to find it the CLAP folder immediately
    auto k1 = i / pluginfilename;
    LOGDETAIL("scanning for binary: {}", k1.u8string().c_str());

    if (fs::exists(k1))
    {
      if (lib.load(k1))
      {
        return true;
      }
    }

    // Strategy 2: try to locate "CLAP/vendorX/plugY.clap"  - derived from "VST3/vendorX/plugY.vst3"
    auto k2 = i / parentfolder / pluginfilename;
    LOGDETAIL("scanning for binary: {}", k2.u8string().c_str());
    if (fs::exists(k2))
    {
      if (lib.load(k2))
      {
        return true;
      }
    }

    // Strategy 3: enumerate folders in CLAP folder and try to locate the plugin in any sub folder (only one level)
    for (const auto &subdir : fs::directory_iterator(i))
    {
      auto k3 = i / subdir / pluginfilename;
      LOGDETAIL("scanning for binary: {}", k3.u8string().c_str());
      if (fs::exists(k3))
      {
        if (lib.load(k3))
        {
          return true;
        }
      }
    }
  }

  return false;
}

Clap::Library *guarantee_clap()
{
#if 1
  auto &lib = clapLibrary();
  // if there is no ClapLibrary yet
  if (!lib._pluginFactory)
  {
    // if this binary does not already contain a CLAP entrypoint - one that does uses that
    // or nothing: when its init() fails or it has no plugins, a separately installed .clap
    // of the same name must not stand in for it
    if (!gOwnEntry && !lib.hasEntryPoint())
    {
      // try to find a clap which filename stem matches our own
      auto kx = os::getParentFolderName();
      auto plugname = os::getBinaryName();
      plugname.append(".clap");

      if (!findPlugin(lib, plugname))
      {
        return nullptr;
      }
    }
    else
    {
      LOGDETAIL("detected entrypoint in this binary");
    }
  }
  if (lib.plugins.empty())
  {
    // with no plugins there is nothing to do..
    LOGINFO("no plugin has been found");
    return nullptr;
  }

  if (!clap_version_is_compatible(lib.plugins[0]->clap_version))
  {
    // CLAP version is not compatible -> eject
    LOGINFO("CLAP version is not compatible");
    return nullptr;
  }
#endif
  return &lib;
}

void release_clap()
{
  // Only an entry whose init() succeeded may be deinit()ed, and only while its binary is
  // still loaded - on Windows a failed load unloads the candidate again but keeps the
  // pointers. Any other library is kept, so its entry is neither deinit()ed nor init()ed again.
  if (!gClapLibrary || !gClapLibrary->_pluginFactory) return;
  if (!gOwnEntry && !gClapLibrary->hasEntryPoint()) return;

  delete gClapLibrary;
  gClapLibrary = nullptr;
}

}  // namespace CLAPAAX
