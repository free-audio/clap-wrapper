//

#include "plugview.h"
#include "wrapper.h"

#include "AAX_IViewContainer.h"
#include "AAX_CAutoreleasePool.h"
#include "AAX_Errors.h"

AAX_IEffectGUI *AAX_CALLBACK Wrapped_AAX_GUI_Create(void)
{
  return new Wrapped_AAX_GUI;
}

Wrapped_AAX_GUI::Wrapped_AAX_GUI()
{
  // init if necessary
}
Wrapped_AAX_GUI::~Wrapped_AAX_GUI()
{
  // shutdown UI
  DeleteViewContainer();
  // The base destructor deletes a container still set through DeleteViewContainer(),
  // which is pure by then. Cleared here, it has none left.
  if (GetViewContainer()) SetViewContainer(nullptr);
}

void Wrapped_AAX_GUI::CreateViewContents()
{
  // loading views and resources
  // this is what the actual CLAP is doing
}

void Wrapped_AAX_GUI::CreateEffectView(void *inSystemWindow)
{
#ifdef WIN32
#define CLAP_WINDOW_API CLAP_WINDOW_API_WIN32;
#elif MAC
#define CLAP_WINDOW_API CLAP_WINDOW_API_COCOA;
#else
#error I don't think we belong here
#endif
  _platformwindow.api = CLAP_WINDOW_API;
  _platformwindow.ptr = inSystemWindow;
#undef CLAP_WINDOW_API

  // a new container takes the place of the old one
  if (_created) DeleteViewContainer();

  auto params = this->GetEffectParameters();
  auto clap = dynamic_cast<ClapAsAAX *>(params);

  // The scan registers the AAX GUI only for a plugin that has one for this kind of window,
  // but a plugin described by its aax-info is not scanned and can get here without one.
  auto gui = (clap && clap->_plugin) ? clap->_plugin->_ext._gui : nullptr;
  bool parented = false;

  if (gui && gui->is_api_supported(clap->_plugin->_plugin, _platformwindow.api, false))
  {
    _clap = clap;

    // introduce this object to the associated wrapper instance
    _clap->_aax_view = this;

    _gui = gui;
    _plugin = _clap->_plugin->_plugin;

    if (_gui->create(_plugin, _platformwindow.api, false))
    {
      _created = true;
      parented = _gui->set_parent(_plugin, &_platformwindow);
      // _gui->set_scale(_plugin, 1.0);
      // Protools on Windows does not support hidpi today:
      // https://kb.avid.com/pkb/articles/en_US/Knowledge/Pro-Tools-and-4K-Resolution-Monitors-on-Windows
    }
  }

  if (!parented)
  {
    // nothing to show, size or destroy later
    DeleteViewContainer();
    return;
  }

  // a created GUI stays hidden until show()
  _gui->show(_plugin);
}

void Wrapped_AAX_GUI::CreateViewContainer()
{
  if (this->GetViewContainerType() == AAX_eViewContainer_Type_HWND ||
      this->GetViewContainerType() == AAX_eViewContainer_Type_NSView)
  {
    this->CreateEffectView(this->GetViewContainerPtr());
  }
}

void Wrapped_AAX_GUI::DeleteViewContainer()
{
  AAX_CAutoreleasePool autorelease;
  if (_clap)
  {
    _clap->_aax_view = nullptr;
    _clap = nullptr;
  }
  if (_gui && _created)
  {
    _gui->destroy(_plugin);
  }
  _created = false;
  _gui = nullptr;
  _plugin = nullptr;
  _resizeInTimer = false;
}

AAX_Result Wrapped_AAX_GUI::GetViewSize(AAX_Point *oEffectViewSize) const
{
  if (!oEffectViewSize) return AAX_ERROR_NULL_ARGUMENT;

  // the host may ask before the GUI exists, and a plugin may have none
  uint32_t w = 0, h = 0;
  if (_gui && _created && _gui->get_size(_plugin, &w, &h))
  {
    // AAX wants the size in float, which is really awkward
    oEffectViewSize->horz = (float)w;
    oEffectViewSize->vert = (float)h;
  }
  else
  {
    oEffectViewSize->horz = 400.f;
    oEffectViewSize->vert = 300.f;
  }

  return AAX_SUCCESS;
}

void Wrapped_AAX_GUI::releasePluginGui()
{
  // the same teardown, which leaves the host's container alone
  DeleteViewContainer();
}

bool Wrapped_AAX_GUI::setWindowSize(uint32_t width, uint32_t height)
{
  if (!_created)
  {
    _resizeInTimer = true;
  }
  auto *vc = GetViewContainer();
  if (vc)
  {
    AAX_Point p((float)height, (float)width);  // yes, on AAX everything is upside down
    return (vc->SetViewSize(p) == AAX_SUCCESS);
  }
  return false;
}

AAX_Result Wrapped_AAX_GUI::TimerWakeup()
{
  // the size to apply is the GUI's own, so it waits for the GUI
  if (_resizeInTimer && _created)
  {
    _resizeInTimer = false;
    AAX_Point size;
    if (GetViewSize(&size) == AAX_SUCCESS)
    {
      _resizeInTimer = !setWindowSize(size.horz, size.vert);
    }
  }
  return AAX_CEffectGUI::TimerWakeup();
}