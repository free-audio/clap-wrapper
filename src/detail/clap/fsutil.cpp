/*

    Copyright (c) 2022 Timo Kaluza (defiantnerd)
                       Paul Walker

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

*/

#include "fsutil.h"
#include <cassert>
#if WIN
#include <windows.h>
#include <shlobj.h>
#include <sstream>
#include "detail/os/osutil_windows.h"
#endif

#if MAC
#include <CoreFoundation/CoreFoundation.h>
#include <iostream>
#endif

#if LIN
#include <dlfcn.h>
#include <iostream>
#endif

#include "../os/osutil.h"

#if STATICALLY_LINKED_CLAP_ENTRY
extern clap_plugin_entry_t const clap_entry;
#endif

namespace Clap
{
#if WIN
fs::path get_known_folder(const KNOWNFOLDERID &id)
{
  wchar_t *buffer{nullptr};

  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &buffer)))
  {
    fs::path data{std::wstring(buffer)};
    CoTaskMemFree(buffer);

    return data;
  }

  else
    return {};
}

std::vector<std::wstring> split_clap_path(const std::wstring &in)
{
  std::vector<std::wstring> res;
  std::wstringstream ss(in);
  std::wstring item;

  while (std::getline(ss, item, L';')) res.push_back(item);

  return res;
}
#endif

std::vector<fs::path> getValidCLAPSearchPaths()
{
  std::vector<fs::path> res;

#if MAC
  extern std::vector<fs::path> getMacCLAPSearchPaths();
  res = getMacCLAPSearchPaths();
  // getSystemPaths(res);
#endif

#if LIN
  res.emplace_back("/usr/lib/clap");
  res.emplace_back(fs::path(getenv("HOME")) / fs::path(".clap"));
#endif

#if WIN
  auto p{get_known_folder(FOLDERID_ProgramFilesCommon)};
  if (fs::exists(p)) res.emplace_back(p / "CLAP");

  auto q{get_known_folder(FOLDERID_LocalAppData)};
  if (fs::exists(q)) res.emplace_back(q / "Programs" / "Common" / "CLAP");

  auto len{::GetEnvironmentVariableW(L"CLAP_PATH", nullptr, 0)};

  if (len > 0)
  {
    std::wstring cp;
    cp.resize(len);
    cp.resize(::GetEnvironmentVariableW(L"CLAP_PATH", &cp[0], len));
    auto paths{split_clap_path(cp)};

    for (const auto &path : paths)
    {
      if (fs::exists(path)) res.emplace_back(path);
    }
  }
#else
  std::string cp;
  auto p = getenv("CLAP_PATH");
  if (p)
  {
    cp = std::string(p);
  }
  auto sep = ':';

  if (!cp.empty())
  {
    size_t pos;
    while ((pos = cp.find(sep)) != std::string::npos)
    {
      auto item = cp.substr(0, pos);
      cp = cp.substr(pos + 1);
      // an empty entry ("a::b", a trailing ':') names no directory, not the current one
      if (!item.empty()) res.emplace_back(item);
    }
    if (!cp.empty()) res.emplace_back(cp);
  }
#endif

  auto paths{res};
  for (const auto &path : paths)
  {
    try
    {
      for (auto subdirectory :
           fs::recursive_directory_iterator(path, fs::directory_options::follow_directory_symlink |
                                                      fs::directory_options::skip_permission_denied))
      {
        try
        {
          if (subdirectory.is_directory()) res.emplace_back(subdirectory.path());
        }
        catch (const fs::filesystem_error &e)
        {
        }
      }
    }
    catch (const fs::filesystem_error &e)
    {
    }
  }

  return res;
}

bool Library::load(const fs::path &path)
{
  // what an earlier call loaded is done with
  unload();

#if MAC
  auto u8path = path.u8string();
  auto cs = CFStringCreateWithBytes(kCFAllocatorDefault, (uint8_t *)u8path.data(), u8path.size(),
                                    kCFStringEncodingUTF8, false);
  auto bundleURL = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, cs, kCFURLPOSIXPathStyle, true);

  _bundle = CFBundleCreate(kCFAllocatorDefault, bundleURL);
  CFRelease(bundleURL);
  CFRelease(cs);

  if (!_bundle)
  {
    return false;
  }

  auto db = CFBundleGetDataPointerForName(_bundle, CFSTR("clap_entry"));
  if (!db)
  {
    // not a CLAP: nothing of it is kept
    unload();
    return false;
  }

  _pluginEntry = (const clap_plugin_entry *)db;

  setupPluginsFromPluginEntry(u8path.c_str());
  return true;
#endif

#if WIN
  _handle = LoadLibraryW(path.native().c_str());
  if (!_handle)
  {
    auto err = ::GetLastError();
    if (err == ERROR_BAD_EXE_FORMAT)
    {
      OutputDebugStringA("This is not a CLAP plugin or has a wrong binary format\n");
    }
    else
    {
      OutputDebugStringA("Unable to load CLAP plugin via LoadLibrary\n");
    }
    return false;
  }

  if (!getEntryFunction(_handle, path.u8string().c_str()))
  {
    // deinit()s an entry that has no plugins, and leaves no pointer into the unloaded binary
    unload();
    return false;
  }
  return true;
#endif

#if LIN
  auto u8path = path.u8string();
  _handle = dlopen(u8path.c_str(), RTLD_LOCAL | RTLD_LAZY);
  if (!_handle) return false;

  auto iptr = dlsym(_handle, "clap_entry");
  if (!iptr)
  {
    // not a CLAP: nothing of it is kept
    unload();
    return false;
  }

  _pluginEntry = (const clap_plugin_entry_t *)iptr;
  setupPluginsFromPluginEntry(u8path.c_str());
  return true;
#endif
}

void Library::unload()
{
  if (_pluginEntry && _initialized)
  {
    _pluginEntry->deinit();
  }
  _initialized = false;

  // all of these point into the binary
  _pluginEntry = nullptr;
  _pluginFactory = nullptr;
  _pluginFactoryVst3Info = nullptr;
  _pluginFactoryVst3InfoIsV1 = false;
  _pluginFactoryAUv2Info = nullptr;
  _pluginFactoryAUv2Legacy = nullptr;
  _pluginFactoryAAXInfo = nullptr;
  _pluginFactoryARAInfo = nullptr;
  _pluginFactoryPresetDiscovery = nullptr;
  plugins.clear();

#if MAC
  if (_bundle)
  {
    CFRelease(_bundle);
    _bundle = nullptr;
  }
#endif

#if LIN
  if (_handle)
  {
    dlclose(_handle);
    _handle = nullptr;
  }
#endif

#if WIN
  // a binary that carries its own entry is not ours to unload
  if (_handle && !_selfcontained)
  {
    FreeLibrary(_handle);
  }
  _handle = nullptr;
#endif
  _selfcontained = false;
}

// getting the information for a VST3 plugin at given index
const clap_plugin_info_as_vst3_t *Library::get_vst3_info(uint32_t index) const
{
  if (_pluginFactoryVst3Info && _pluginFactoryVst3Info->get_vst3_info)
  {
    return _pluginFactoryVst3Info->get_vst3_info(_pluginFactoryVst3Info, index);
  }
  return nullptr;
}

// getting the compatibility information for the VST3 IPluginCompatibility interface
const char *Library::get_vst3_compatibility() const
{
  // get_vst3_compatibility is only part of the factory struct since version 1
  if (_pluginFactoryVst3Info && _pluginFactoryVst3InfoIsV1 &&
      _pluginFactoryVst3Info->get_vst3_compatibility)
  {
    return _pluginFactoryVst3Info->get_vst3_compatibility(_pluginFactoryVst3Info);
  }
  return nullptr;
}

// getting the information for a AAX plugin at given index
const clap_plugin_info_as_aax_t *Library::get_aax_info(uint32_t index) const
{
  if (_pluginFactoryAAXInfo && _pluginFactoryAAXInfo->get_aax_info)
  {
    return _pluginFactoryAAXInfo->get_aax_info(_pluginFactoryAAXInfo, index);
  }
  return nullptr;
}

#if WIN
bool Library::getEntryFunction(HMODULE handle, const char *path)
{
  if (handle)
  {
    _pluginEntry = reinterpret_cast<const clap_plugin_entry *>(GetProcAddress(handle, "clap_entry"));
    if (_pluginEntry)
    {
      setupPluginsFromPluginEntry(path);
    }
  }
  return (_pluginEntry && !plugins.empty());
}
#endif

void Library::useStaticEntry(const clap_plugin_entry_t *entry, const char *path)
{
  if (!entry) return;
  // This is called against a process-wide Library on every plugin
  // instantiation (and the constructor may already have wired the same
  // entry under STATICALLY_LINKED_CLAP_ENTRY). clap_entry->init() must only
  // run once per deinit and the descriptor list must not accumulate
  // duplicates, so a repeated call with an already-initialized entry is a
  // no-op.
  if (_pluginEntry == entry && _initialized) return;
  _pluginEntry = entry;
  _selfcontained = true;
  setupPluginsFromPluginEntry(path ? path : "");
}

void Library::setupPluginsFromPluginEntry(const char *path)
{
  // the flag belongs to the entry set now; an incompatible one gets no init()
  _initialized = false;
  if (clap_version_is_compatible(_pluginEntry->clap_version))
  {
    if (_pluginEntry->init(path))
    {
      _initialized = true;
      _pluginFactory =
          static_cast<const clap_plugin_factory *>(_pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_ID));
      // prefer the newer version of the vst3 factory info, fall back to version 0
      _pluginFactoryVst3Info = static_cast<decltype(_pluginFactoryVst3Info)>(
          _pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_INFO_VST3_V1));
      _pluginFactoryVst3InfoIsV1 = (_pluginFactoryVst3Info != nullptr);
      if (!_pluginFactoryVst3Info)
      {
        _pluginFactoryVst3Info = static_cast<decltype(_pluginFactoryVst3Info)>(
            _pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_INFO_VST3));
      }
      _pluginFactoryAUv2Info = static_cast<decltype(_pluginFactoryAUv2Info)>(
          _pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_INFO_AUV2));
      _pluginFactoryAUv2Legacy = static_cast<decltype(_pluginFactoryAUv2Legacy)>(
          _pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_INFO_AUV2_LEGACY));
      _pluginFactoryAAXInfo = static_cast<decltype(_pluginFactoryAAXInfo)>(
          _pluginEntry->get_factory(CLAP_PLUGIN_FACTORY_INFO_AAX));
      _pluginFactoryARAInfo =
          static_cast<const clap_ara_factory_t *>(_pluginEntry->get_factory(CLAP_EXT_ARA_FACTORY));

      _pluginFactoryPresetDiscovery = static_cast<const clap_preset_discovery_factory_t *>(
          _pluginEntry->get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID));
      if (!_pluginFactoryPresetDiscovery)
      {
        _pluginFactoryPresetDiscovery = static_cast<const clap_preset_discovery_factory_t *>(
            _pluginEntry->get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT));
      }

      // detect plugins that do not check the CLAP_PLUGIN_FACTORY_ID
      if ((void *)_pluginFactory == (void *)_pluginFactoryVst3Info)
      {
        // in this case, don't trust anything from there
        _pluginFactoryVst3Info = nullptr;
        _pluginFactoryVst3InfoIsV1 = false;
        _pluginFactoryAUv2Info = nullptr;
        _pluginFactoryAUv2Legacy = nullptr;
        _pluginFactoryAAXInfo = nullptr;
        _pluginFactoryARAInfo = nullptr;
        _pluginFactoryPresetDiscovery = nullptr;
      }

      // an entry without a plugin factory has no plugins
      auto count = _pluginFactory ? _pluginFactory->get_plugin_count(_pluginFactory) : 0;

      for (decltype(count) i = 0; i < count; ++i)
      {
        auto desc = _pluginFactory->get_plugin_descriptor(_pluginFactory, i);
        if (desc && clap_version_is_compatible(desc->clap_version))
        {
          plugins.push_back(desc);
        }
        else
        {
          // incompatible
        }
      }
    }
  }
}

#if WIN || LIN
// This is a small stub to resolve the self dll. MacOs uses a different approach
// in sharedLibraryBundlePath
static void ffeomwe()
{
}
#endif

Library::Library()
{
#if STATICALLY_LINKED_CLAP_ENTRY
  _pluginEntry = &clap_entry;
  _selfcontained = true;
  auto const path = os::getPluginPath();
  setupPluginsFromPluginEntry(path.u8string().c_str());
  return;
#endif

#if WIN
  HMODULE selfmodule;
  if (GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          (LPCWSTR)ffeomwe, &selfmodule))
  {
    if (this->getEntryFunction(selfmodule, os::getModulePath(selfmodule).u8string().c_str()))
    {
      _selfcontained = true;
    }
  }
#endif

#if LIN
  Dl_info info;
  if (dladdr(reinterpret_cast<const void *>(&ffeomwe), &info) && info.dli_fname[0])
  {
    auto lhandle = dlopen(info.dli_fname, RTLD_LOCAL | RTLD_LAZY);
    if (lhandle)
    {
      // in this binary only: a null handle would search every library loaded globally
      auto liptr = (int *)dlsym(lhandle, "clap_entry");
      if (liptr)
      {
        _handle = lhandle;  // as a result the Library dtor will dlclose me
        _pluginEntry = (const clap_plugin_entry_t *)liptr;
        _selfcontained = true;

        setupPluginsFromPluginEntry(info.dli_fname);
      }
      else
      {
        dlclose(lhandle);
      }
    }
  }
#endif

#if MAC
  extern std::string toString(const CFStringRef aString);
  extern fs::path sharedLibraryBundlePath();
  auto selfp = sharedLibraryBundlePath();
  if (!selfp.empty())
  {
    std::string name = selfp.u8string();
    CFURLRef bundleUrl = CFURLCreateFromFileSystemRepresentation(
        nullptr, (const unsigned char *)name.c_str(), name.size(), true);
    if (bundleUrl)
    {
      auto pluginBundle = CFBundleCreate(nullptr, bundleUrl);
      CFRelease(bundleUrl);

      if (pluginBundle)
      {
        auto db = CFBundleGetDataPointerForName(pluginBundle, CFSTR("clap_entry"));
        if (db)
        {
          _bundle = pluginBundle;
          _pluginEntry = (const clap_plugin_entry_t *)db;
          _selfcontained = true;

          setupPluginsFromPluginEntry(selfp.u8string().c_str());
        }
        else
        {
          CFRelease(pluginBundle);
        }
      }
    }
  }
#endif
}

Library::~Library()
{
  unload();
}

}  // namespace Clap
