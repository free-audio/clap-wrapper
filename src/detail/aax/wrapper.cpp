/*
    CLAP as AAX

    Copyright (c) 2024-2026 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
    
    This AAX opens a CLAP plugin and matches all corresponding AAX calls to it.
    For the AAX Host it is a AAX plugin, for the CLAP plugin it is a CLAP host.

*/

#include "wrapper.h"
#include <algorithm>
#include <cmath>
// #include "clap_proxy.h"
#include "AAX.h"
#include "AAX_ICollection.h"
#include "AAX_IComponentDescriptor.h"
#include "AAX_IEffectDescriptor.h"
#include "AAX_IPropertyMap.h"
#include "AAX_Exception.h"
#include "AAX_Errors.h"
#include "AAX_Assert.h"
#include "AAX_Init.h"
// #include <Topology/AAX_CMonolithicParameters.h> <- this introduces way too much clutter

// ----[CLAP]-----------------------------------------------------------------------

#include "factory.h"

// ---------------------------------------------------------------------------------
#include "detail/shared/util.h"

// ----[AAX WRAPPER]----------------------------------------------------------------
#include "process.h"
#include "categories.h"
#include "util.h"
#include "clapwrapper/aax.h"
#include "plugview.h"
#include "detail/os/osutil.h"

// ---------------------------------------------------------------------------------
#include <iostream>
#include <vector>
#include <sstream>
#include <algorithm>
#include <unordered_map>

#include "audioconfig.h"

// #include <mutex>
// #include <functional>

// The instances alive, each with the serial of its registration. An instance created after
// another one was destroyed may get its address, so the address alone does not tell whether
// a callback meant for the old one has found it.
class ClapAsAAXRegistry
{
 public:
  static uint64_t Register(ClapAsAAX *instance)
  {
    std::lock_guard<std::mutex> lock(GetMutex());
    static uint64_t lastSerial = 0;
    GetSet()[instance] = ++lastSerial;
    return lastSerial;
  }
  static void Unregister(ClapAsAAX *instance)
  {
    std::lock_guard<std::mutex> lock(GetMutex());
    GetSet().erase(instance);
  }
  static bool Exists(ClapAsAAX *instance, uint64_t serial)
  {
    std::lock_guard<std::mutex> lock(GetMutex());
    auto it = GetSet().find(instance);
    return it != GetSet().end() && it->second == serial;
  }

 private:
  static std::unordered_map<ClapAsAAX *, uint64_t> &GetSet()
  {
    static std::unordered_map<ClapAsAAX *, uint64_t> set;
    return set;
  }
  static std::mutex &GetMutex()
  {
    static std::mutex mtx;
    return mtx;
  }
};

int32_t AAX_CALLBACK
AAXWrapper_inInstanceInitProc(const SAAX_Wrapper_AlgorithmicContext *inInstanceContextPtr,
                              AAX_EComponentInstanceInitAction inAction)
{
  auto self = inInstanceContextPtr->mPrivateData->wrapper;
  const auto serial = inInstanceContextPtr->mPrivateData->serial;
  switch (inAction)
  {
    case AAX_eComponentInstanceInitAction_AddingNewInstance:
      LOGDETAIL("adding new instance");
      // A non-zero return keeps Pro Tools from creating the instance
      // (AAX_CInstanceInitProc), the answer to a plugin that refuses to
      // activate. One whose start_processing() failed is still created, and
      // the render path answers with silence while it stays down.
      if (!self->addInstance()) return AAX_ERROR_NOT_INITIALIZED;
      break;
    case AAX_eComponentInstanceInitAction_RemovingInstance:
      LOGDETAIL("removing instance");
      if (ClapAsAAXRegistry::Exists(self, serial))
      {
        self->removeInstance();
      }
      else
      {
        LOGDETAIL("instance to be removed does not exists anymore");
      }
      break;
    case AAX_eComponentInstanceInitAction_ResetInstance:
      LOGDETAIL("resetting instance");
      if (ClapAsAAXRegistry::Exists(self, serial))
      {
        self->resetInstance();
      }
      break;
    default:
      break;
  }
  return AAX_SUCCESS;
}

int32_t AAX_CALLBACK AAXWrapper_BackgroundProc()
{
  // Pro Tools calls this on a thread of its own, while everything onIdle()
  // does is main-thread work: the os layer's main-thread timer drives it (see
  // EffectInit()).
  return AAX_SUCCESS;
}

// ---------------------------------------------------------------------------------------------

// --------------------------------------------------------------------------------------------------------

// AAX needs all the description for a component in advance - there is no dynamic thing in here.
static void DescribeAlgorithmComponent(AAX_IComponentDescriptor *outDesc,
                                       const Clap::Library *clapFactory, uint32_t plugindex,
                                       const clap_plugin_info_as_aax_t *aax_plugin_info,
                                       const CLAPAAX::plugin_bus_info_t &businfo,
                                       const CLAPAAX::stemformat_combi_t &stemformat)
{
  AAX_CheckedResult err;

  const clap_plugin_descriptor_t *clapDescriptor = clapFactory->plugins[plugindex];

  // Describe algorithm's context structure
  //
  // Add outputs, meters, info, etc
  err = outDesc->AddAudioIn(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mAudioInputs));
  err = outDesc->AddAudioOut(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mAudioOutputs));
  err = outDesc->AddAudioBufferLength(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mNumSamples));
  err = outDesc->AddClock(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mClock));

  // err = outDesc->AddMeters( AAX_FIELD_INDEX (SAAX_Wrapper_AlgorithmicContext, mMeters), setupInfo.mMeterIDs, static_cast<uint32_t>(setupInfo.mNumMeters) );
  err = outDesc->AddPrivateData(
      AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mMeters), sizeof(float),
      AAX_ePrivateDataOptions_DefaultOptions);  //Just here to fill the port.  Not used.

  // Register MIDI nodes. To avoid context corruption, register small blocks of private data for fields where a node is not needed
  AAX_CFieldIndex globalNodeID = AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mGlobalNode);
  AAX_CFieldIndex localInputNodeID = AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mInputNode);
  AAX_CFieldIndex localOutputNodeID = AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mOutputNode);
  AAX_CFieldIndex transportNodeID = AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mTransportNode);

  // Global MIDI node — not currently used
  err = outDesc->AddPrivateData(globalNodeID, sizeof(float), AAX_ePrivateDataOptions_DefaultOptions);

  // a mask the aax-info leaves at 0 is not set; a node without channels would be of no use
  const auto channelMask = [](uint32_t mask) { return mask != 0 ? mask : 0xFFFFu; };

  // Local MIDI input node
  if (businfo.has_midi_in)
  {
    if (aax_plugin_info && aax_plugin_info->midi_in_name)
      err = outDesc->AddMIDINode(localInputNodeID, AAX_eMIDINodeType_LocalInput,
                                 aax_plugin_info->midi_in_name,
                                 channelMask(aax_plugin_info->midi_in_channel_mask));
    else
      err = outDesc->AddMIDINode(localInputNodeID, AAX_eMIDINodeType_LocalInput,
                                 businfo.midi_in_name.c_str(), 0xFFFF);
  }
  else
  {
    err =
        outDesc->AddPrivateData(localInputNodeID, sizeof(float), AAX_ePrivateDataOptions_DefaultOptions);
  }

  // Local MIDI output node
  if (businfo.has_midi_out)
  {
    if (aax_plugin_info && aax_plugin_info->midi_out_name)
      err = outDesc->AddMIDINode(localOutputNodeID, AAX_eMIDINodeType_LocalOutput,
                                 aax_plugin_info->midi_out_name,
                                 channelMask(aax_plugin_info->midi_out_channel_mask));
    else
      err = outDesc->AddMIDINode(localOutputNodeID, AAX_eMIDINodeType_LocalOutput,
                                 businfo.midi_out_name.c_str(), 0xFFFF);
  }
  else
  {
    err = outDesc->AddPrivateData(localOutputNodeID, sizeof(float),
                                  AAX_ePrivateDataOptions_DefaultOptions);
  }

  if (true)  // setupInfo.mNeedsTransport)
    err = outDesc->AddMIDINode(transportNodeID, AAX_eMIDINodeType_Transport, "Transport", 0xffff);
  else
    err = outDesc->AddPrivateData(
        transportNodeID, sizeof(float),
        AAX_ePrivateDataOptions_DefaultOptions);  //Just here to fill the port.  Not used.

  //Add pointer to the data model instance and other interesting information.
  err =
      outDesc->AddPrivateData(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mPrivateData),
                              sizeof(SAAX_Wrapper_PrivateData), AAX_ePrivateDataOptions_DefaultOptions);

  //Add a "state number" counter for deferred parameter updates
  err = outDesc->AddDataInPort(AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mCurrentStateNum),
                               sizeof(uint64_t));

  // Register processing callbacks
  //
  // Create a property map
  AAX_IPropertyMap *const properties = outDesc->NewPropertyMap();
  if (!properties) err = AAX_ERROR_NULL_OBJECT;
  //
  // Generic properties

  uint32_t manu_id = AAXIDfromString(clapDescriptor->vendor);
  uint32_t prod_id = AAXIDfromString(clapDescriptor->id);
  if (aax_plugin_info)
  {
    // optionally override generated manufacturer id
    auto o_manu_id = aax_plugin_info->id_manufacturer;
    if (o_manu_id != 0)
    {
      manu_id = o_manu_id;
    }

    // optionally override generated product id
    auto o_prod_id = aax_plugin_info->id_product;
    if (o_prod_id != 0)
    {
      prod_id = o_prod_id;
    }
  }
  err = properties->AddProperty(AAX_eProperty_ManufacturerID, manu_id);
  err = properties->AddProperty(AAX_eProperty_ProductID, prod_id);
  err = properties->AddProperty(AAX_eProperty_CanBypass, true);
  // err = properties->AddProperty(AAX_eProperty_UsesClientGUI, true);  // true means that it uses auto-GUI by the host, CLAPs have their own UI

  // Stem format -specific properties
  err = properties->AddProperty(AAX_eProperty_InputStemFormat, stemformat.format_in);
  err = properties->AddProperty(AAX_eProperty_OutputStemFormat, stemformat.format_out);

  // multi/mono should not be the same
  err = properties->AddProperty(AAX_eProperty_Constraint_MultiMonoSupport, 0);

  // ID properties
  // Use explicit plugin ID from extension if provided, otherwise auto-generate from id + stem name
  uint32_t pluginID = stemformat.plugin_id;
  if (pluginID == 0)
  {
    std::string p(fmt::format("{} - {}", clapDescriptor->id, stemformat.name));
    pluginID = AAXIDfromString(p.c_str());
  }
  err = properties->AddProperty(AAX_eProperty_PlugInID_Native, pluginID);
  err =
      properties->AddProperty(AAX_eProperty_Constraint_Location, AAX_eConstraintLocationMask_DataModel);

  // Register Native callback
  err = outDesc->AddProcessProc_Native<SAAX_Wrapper_AlgorithmicContext>(
      AAXWrapper_AlgorithmProcessProc, properties, AAXWrapper_inInstanceInitProc,
      AAXWrapper_BackgroundProc);
}

/*

  Some explanations on the AAX wording:

  Package:      the plugin dll/bundle
  Effect:       a certain plugin within the dll/bundle. there can more 1+ components in one package
  Component:    the plugins with a certain configuration, like stem formats or different bus settings etc.  

  this is a variant of the DescribeAlgorithmComponent function of the AAX example plugins
  It usually fills out ONE effect, but this is matching only one CHannel/Stemformat configuration

  CLAP can have multiple configurations therefore this function checks for all possible bus/stem configurations
  in a AAX system and creates descriptors for each variant.

  The stem format will be set in the descriptor. EffectInit() is getting the stem format back from the controller
  and initializes the bus configuration. The IDs must differ for each configuration, this will be taken care of here
  by adding a description string to the plugin id and generating appropriate IDs for each Plugin/Stemformat tupel.

  Instead of returning one outDescriptor a lambda function will be called for each descriptor.

*/

static AAX_Result DescribeEffectFromClap(AAX_IEffectDescriptor *outDescriptor,
                                         const Clap::Library *clapFactory, uint32_t plugindex,
                                         const CLAPAAX::plugin_bus_info_t &businfo)
{
  using namespace CLAPAAX;

  const clap_plugin_descriptor_t *clapDescriptor = clapFactory->plugins[plugindex];
  const clap_plugin_info_as_aax_t *aax_plugin_info = nullptr;
  if (clapFactory->_pluginFactoryAAXInfo)
  {
    aax_plugin_info = clapFactory->get_aax_info(plugindex);
  }

  // TODO: list all stem formats

  //MessageBoxA(NULL, "Debugger", "Halted!", MB_OK);
  //_CrtDbgBreak();

  AAX_CheckedResult err;
  AAX_IComponentDescriptor *const compDesc = outDescriptor->NewComponentDescriptor();
  if (!compDesc) err = AAX_ERROR_NULL_OBJECT;

  // add the plugin name(s)
  LOGDETAIL("generating names:");
  auto list = generateShortStrings(clapDescriptor->name);
  for (const auto &e : list)
  {
    LOGDETAIL(e.c_str());
    err = outDescriptor->AddName(e.c_str());
  }

  // get AAX Plugin category uint32_t bitfield from override
  if (aax_plugin_info && aax_plugin_info->aax_features != 0)
  {
    outDescriptor->AddCategory(aax_plugin_info->aax_features);
  }
  else
  {  // , or derive from feature string
    err = outDescriptor->AddCategory(clapCategoriesToAAX(clapDescriptor->features));
  }

  // The SDK reads these two from the effect descriptor; in a ProcessProc's
  // property map they are not applied.
  AAX_IPropertyMap *const effectProperties = outDescriptor->NewPropertyMap();
  if (!effectProperties) err = AAX_ERROR_NULL_OBJECT;
  // clap.state is [main-thread]
  err = effectProperties->AddProperty(AAX_eProperty_RequiresChunkCallsOnMainThread, true);
  // no separate UI and DSP
  err = effectProperties->AddProperty(AAX_eProperty_Constraint_Topology,
                                      AAX_eConstraintTopology_Monolithic);
  err = outDescriptor->SetProperties(effectProperties);

  // Effect components

  // Algorithm component
  for (const auto &c : businfo.stemformats)
  {
    // repeat for each bus config

    err = compDesc->Clear();
    DescribeAlgorithmComponent(compDesc, clapFactory, plugindex, aax_plugin_info, businfo, c);
    err = outDescriptor->AddComponent(compDesc);
  }
  // plugin
  err = outDescriptor->AddProcPtr(reinterpret_cast<void *>(ClapAsAAX_Create),
                                  kAAX_ProcPtrID_Create_EffectParameters);

  // GUI; without one, Pro Tools shows its generic controls instead of an empty window
  if (businfo.has_gui)
  {
    err = outDescriptor->AddProcPtr((void *)Wrapped_AAX_GUI_Create, kAAX_ProcPtrID_Create_EffectGUI);
  }

#if 0
	// Data model
	err = outDescriptor->AddResourceInfo ( AAX_eResourceType_PageTable, "DemoGainPages.xml" );
	
	// Effect's meter display properties
	//
	// Input meter
	{
		AAX_IPropertyMap* const meterProperties = outDescriptor->NewPropertyMap();
		if ( !meterProperties )
			err = AAX_ERROR_NULL_OBJECT;
		
		err = meterProperties->AddProperty ( AAX_eProperty_Meter_Type, AAX_eMeterType_Input );
		err = meterProperties->AddProperty ( AAX_eProperty_Meter_Orientation, AAX_eMeterOrientation_Default );
		err = outDescriptor->AddMeterDescription( cDemoGain_MeterID[eMeterTap_PreGain], "Input", meterProperties );
	}
	// Output meter
	{
		AAX_IPropertyMap* const meterProperties = outDescriptor->NewPropertyMap();
		if ( !meterProperties )
			err = AAX_ERROR_NULL_OBJECT;
		
		err = meterProperties->AddProperty ( AAX_eProperty_Meter_Type, AAX_eMeterType_Output );
		err = meterProperties->AddProperty ( AAX_eProperty_Meter_Orientation, AAX_eMeterOrientation_Default );
		err = outDescriptor->AddMeterDescription( cDemoGain_MeterID[eMeterTap_PostGain], "Output", meterProperties );
	}
#endif
  return err;
}

AAX_Result GetEffectDescriptions(AAX_ICollection *outCollection)
{
#if 0
  {
    auto pid = GetCurrentProcessId();

    ::MessageBoxA(0, fmt::format("Attach Debugger to Process {}", pid).c_str(), "AAX WRAPPER HALT",
                  MB_OK);
    ::_CrtDbgBreak();
  }
#endif
  AAX_CheckedResult err;

  // get CLAP factory and plugins
  auto *factory = CLAPAAX::guarantee_clap();

  if (factory == nullptr || factory->plugins.empty())
  {
    return AAX_ERROR_NULL_OBJECT;
  }
  // MessageBox(NULL, "ATTACH", "ME", MB_OK);
  // describe the plugins

  if (!factory->plugins.empty())
  {
    // setting up package format: the aax-info's names where it gives them, otherwise the
    // first plugin's, as its members are optional
    auto &plug = factory->plugins[0];
    const auto *info = factory->_pluginFactoryAAXInfo;
    const char *manufacturer =
        (info && info->package_manufacturer) ? info->package_manufacturer : plug->vendor;
    const char *package = (info && info->package_name) ? info->package_name : plug->name;
    outCollection->SetManufacturerName(manufacturer ? manufacturer : "");
    outCollection->AddPackageName(package ? package : "");
    outCollection->SetPackageVersion(info ? info->package_version : 1);

    const uint32_t N = (uint32_t)factory->plugins.size();
    for (uint32_t i = 0; i < N; ++i)
    {
      auto businfo = CLAPAAX::getAvailableBusConfigs(factory, i);

      if (businfo.stemformats.empty())
      {
        LOGINFO("no valid stem formats determined, skipping plugin {}", factory->plugins[i]->id);
        continue;
      }

      AAX_IEffectDescriptor *const effectDescriptor = outCollection->NewDescriptor();

      if (effectDescriptor)
      {
        AAX_SWALLOW_MULT(err = DescribeEffectFromClap(effectDescriptor, factory, i, businfo);

                         // using the clap-plugin id to get it back from the host controller
                         err = outCollection->AddEffect(factory->plugins[i]->id, effectDescriptor););
      }
    }
  }
  else
  {
    err = AAX_ERROR_NULL_OBJECT;
  }

  return err;
}

AAX_CEffectParameters *ClapAsAAX_Create_WithConfig(const char *effect_id, int busconfig)
{
  LOGINFO(
      fmt::format("---- creating AAX wrapper from extension: {} with config {}", effect_id, busconfig));
  auto result = new ClapAsAAX(effect_id, busconfig);
  return result;
}

AAX_CEffectParameters *AAX_CALLBACK ClapAsAAX_Create()
{
  // returning an empty shell
  LOGINFO("-------------------------------------------------------------------------------------");
  return new ClapAsAAX();
}
ClapAsAAX::ClapAsAAX()
  : AAX_CEffectParameters()
  , Clap::IHost()
  , Clap::IAutomation()
  , os::IPlugObject()
  , _os_attached([this] { os::attach(this); }, [this] { os::detach(this); })
{
  _registrySerial = ClapAsAAXRegistry::Register(this);
  _activated = false;
}

ClapAsAAX::ClapAsAAX(const char *effectid, int busconfig)
  : AAX_CEffectParameters()
  , Clap::IHost()
  , Clap::IAutomation()
  , os::IPlugObject()
  , _os_attached([this] { os::attach(this); }, [this] { os::detach(this); })
  , _predetermined_effectid(effectid)
  , _predetermined_busconfig(busconfig)
{
  _registrySerial = ClapAsAAXRegistry::Register(this);
  _activated = false;
}

ClapAsAAX::~ClapAsAAX()
{
  // an instance init call from now on finds nothing to remove
  ClapAsAAXRegistry::Unregister(this);

  // Pro Tools does not shut down properly when closed via [X] and may skip
  // Uninitialize(), so we must clean up defensively.
  releasePlugin();
}

AAX_Result ClapAsAAX::Uninitialize()
{
  // The base class deletes the controller _aax_ctrl points to and removes the
  // parameters, and the plugin may still call into both while it is
  // deactivated and destroyed.
  releasePlugin();
  auto result = AAX_CEffectParameters::Uninitialize();
  _aax_ctrl = nullptr;
  return result;
}

void ClapAsAAX::releasePlugin()
{
  // no idle tick may reach the plugin from here on
  _os_attached.off();

  std::lock_guard<std::recursive_mutex> lifecycle(_lifecycleLock);
  if (!_plugin) return;

  // AAX does not order the GUI's teardown before this, and the GUI must not outlive the
  // plugin
  if (_aax_view) _aax_view->releasePluginGui();

  stopProcessing();
  deactivatePlugin();
  {
    // a render may still be under way
    ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
    _processAdapter.reset();
  }
  {
    // the parameters outlive the plugin, and a conversion may be running
    std::lock_guard<std::recursive_mutex> lock(_pluginAccess->lock);
    _pluginAccess->plugin = nullptr;
    _pluginAccess->params = nullptr;
  }
  // CLAP destroy(); the plugin may call back into this host while it runs
  _plugin.reset();
}

AAX_Result ClapAsAAX::EffectInit()
{
  using namespace Clap;

  // when this is being called, the plugin is not connected at all, so
  // the actual (AAX) plugin id is being retrieved from the controller.

  //
  AAX_CString m;

  _aax_ctrl = Controller();
  _aax_ctrl->GetEffectID(&m);

  if (!_predetermined_effectid.empty())
  {
    m = _predetermined_effectid;
  }

  LOGINFO(fmt::format("AAX Effect Init for '{}'", m.StdString().c_str()));

  AAX_CString hostname;
  if (AAX_SUCCESS == _aax_ctrl->GetHostName(&hostname)) _underlying_hostname = hostname.StdString();

  _library = CLAPAAX::guarantee_clap();
  if (_library)
  {
    _plugin = Clap::Plugin::createInstance(_library->_pluginFactory, m.StdString(), this);
  }

  if (_plugin)
  {
    if (_plugin->initialize())
    {
      // TODO: initialize calls wrapper specifics and sets up all busses etc.
      {
        if (_plugin->_ext._configurable_audio_ports)
        {
          // configurable - yeah! apply the configuration
          AAX_EStemFormat stem_in, stem_out;
          _aax_ctrl->GetInputStemFormat(&stem_in);
          _aax_ctrl->GetOutputStemFormat(&stem_out);

          auto audioports = _plugin->_ext._audioports;

          auto numInPorts = audioports ? audioports->count(_plugin->_plugin, true) : 0;
          auto numOutPorts = audioports ? audioports->count(_plugin->_plugin, false) : 0;

          // The stem configures the main ports only: the component declares no
          // side-chain or aux stems, and CLAP leaves the other ports as they are.
          // Built like the scan's probe, so a stem it accepted applies here too. A stem
          // without channels - None, which an aax-info may give an instrument that still
          // has an input - leaves its port as it is, and the port gets silence.
          clap_audio_port_configuration_request rq;
          if (numInPorts > 0 && AAX_STEM_FORMAT_CHANNEL_COUNT(stem_in) > 0)
          {
            CLAPAAX::buildStemRequest(rq, true, 0, stem_in);
            _configuration_requests.emplace_back(rq);
          }
          if (numOutPorts > 0 && AAX_STEM_FORMAT_CHANNEL_COUNT(stem_out) > 0)
          {
            CLAPAAX::buildStemRequest(rq, false, 0, stem_out);
            _configuration_requests.emplace_back(rq);
          }

          if (!_configuration_requests.empty() &&
              !_plugin->_ext._configurable_audio_ports->apply_configuration(
                  _plugin->_plugin, _configuration_requests.data(),
                  (uint32_t)_configuration_requests.size()))
          {
            LOGINFO(fmt::format(
                "audio port configuration could not be applied. Ports {}/{} with {}/{} channels",
                numInPorts, numOutPorts, AAX_STEM_FORMAT_CHANNEL_COUNT(stem_in),
                AAX_STEM_FORMAT_CHANNEL_COUNT(stem_out)));
            return AAX_ERROR_NOT_INITIALIZED;
          }
        }
        else
        {
          // when no configurable audio ports exist, the CLAP just works with the
          // given audio port config and predefined audio configuration
        }
      }

      // set samplerate

      // set samplerate
      AAX_CSampleRate sr;
      _aax_ctrl->GetSampleRate(&sr);
      _plugin->setSampleRate(sr);

      // set the blocksizes
      // AAX does not communicate about block sizes at all, which is a weird design decision
      // but since AVID hosts are the only relevant AAX hosts and they use maximum of 1024 samples
      // this is what we provide.
      _plugin->setBlockSizes(gAAXMinBlockSizeInSamples, gAAXMaxBlockSizeInSamples);
      // set signallatency
      _aax_ctrl->SetSignalLatency(0);
    }
    else
    {
      _plugin.reset();
    }
  }

  if (_plugin && !_plugin->_ext._noteports)
  {
    const auto *info = CLAPAAX::getAAXInfo(_library, _plugin->_plugin->desc->id);
    if (info && (info->midi_in_name || info->midi_out_name))
    {
      LOGINFO("the aax-info of '{}' names MIDI nodes, but the plugin has no note ports",
              _plugin->_plugin->desc->id);
    }
  }

  if (!_plugin)
  {
    // Pro Tools does not create an instance whose EffectInit() failed
    LOGINFO("[ERROR] plugin '{}' could not be created", m.StdString());
    return AAX_ERROR_NOT_INITIALIZED;
  }
  AAX_ASSERT(_activated == false);

  // onIdle() from the os layer's timer on the main thread - the thread the
  // plugin was just created on, and so the one clap_host_thread_check calls main
  _os_attached.on();
  return AAX_SUCCESS;
}

// this is called for each registered field, this is being used to reset the pointer
// to the actual wrapper plugin instance.
AAX_Result ClapAsAAX::ResetFieldData(AAX_CFieldIndex iFieldIndex, void *oData, uint32_t iDataSize) const
{
  //If this is the MonolithicParameters field, let's initialize it to our this pointer.
  if (iFieldIndex == AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mPrivateData))
  {
    LOGINFO("Resetting the private field data pointing back to the wrapper");

    //Make sure everything is at least initialized to 0.
    AAX_ASSERT(iDataSize == sizeof(SAAX_Wrapper_PrivateData));
    memset(oData, 0, iDataSize);

    //Set all of the private data variables.
    SAAX_Wrapper_PrivateData *privatedata = static_cast<SAAX_Wrapper_PrivateData *>(oData);
    privatedata->wrapper = (ClapAsAAX *)this;  // wrap away the weird const of the function declaration
    privatedata->serial = _registrySerial;
    return AAX_SUCCESS;
  }

  // The host asks for private data only, and for all of it before the first render. So a MIDI node
  // that comes here is none: the component was described without it.
  if (iFieldIndex == AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mInputNode))
  {
    if (_midi.inputNode)
    {
      LOGINFO("the plugin takes MIDI, but was described without a MIDI input");
    }
    _inputNodeIsPlaceholder = true;
  }
  if (iFieldIndex == AAX_FIELD_INDEX(SAAX_Wrapper_AlgorithmicContext, mOutputNode))
  {
    if (_midi.outputNode)
    {
      LOGINFO("the plugin sends MIDI, but was described without a MIDI output");
    }
    _outputNodeIsPlaceholder = true;
  }

  //Call into the base class to clear all other private data.
  return AAX_CEffectParameters::ResetFieldData(iFieldIndex, oData, iDataSize);
}

AAX_Result ClapAsAAX::GetParameterIsAutomatable(AAX_CParamID iParameterID, AAX_CBoolean *itIs) const
{
  auto n = this->_parameterMap.find(iParameterID);
  if (n != _parameterMap.end())
  {
    if (!itIs) return AAX_ERROR_NULL_ARGUMENT;
    // a boolean, not the flag's bit
    *itIs = n->second->isAutomatable() ? 1 : 0;
    return AAX_SUCCESS;
  }
  return AAX_ERROR_INVALID_PARAMETER_ID;
}

AAX_Result ClapAsAAX::GetParameterNumberOfSteps(AAX_CParamID iParameterID, int32_t *aNumSteps) const
{
  if (!aNumSteps) return AAX_ERROR_NULL_ARGUMENT;

  auto n = this->_parameterMap.find(iParameterID);
  if (n == _parameterMap.end())
  {
    // not one of ours - the base class owns any parameter we did not add
    return AAX_CEffectParameters::GetParameterNumberOfSteps(iParameterID, aNumSteps);
  }

  if (!n->second->isStepped())
  {
    // A continuous CLAP parameter has no step count of its own, but AAX still
    // requires a positive one: AAX_IParameter::SetNumberOfSteps documents that
    // "numSteps MUST be greater than zero. All other values may be considered
    // an error by the host." AAX_CParameter already carries the right default
    // for that case - 128, one full turn of a Command|8 style encoder - so let
    // the base class report it rather than inventing a number here.
    return AAX_CEffectParameters::GetParameterNumberOfSteps(iParameterID, aNumSteps);
  }

  *aNumSteps = (int32_t)n->second->stepCount();
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetParameterValueString(AAX_CParamID iParameterID, AAX_IString *oValueString,
                                              int32_t iMaxLength) const
{
  // the base class loses iMaxLength on its way through AAX_CParameter::GetValueString()
  const AAX_IParameter *param = mParameterManager.GetParameterByID(iParameterID);
  if (param && _parameterMap.count(iParameterID) != 0)
  {
    return GetParameterStringFromValue(iParameterID, param->GetNormalizedValue(), oValueString,
                                       iMaxLength);
  }
  return AAX_CEffectParameters::GetParameterValueString(iParameterID, oValueString, iMaxLength);
}

AAX_Result ClapAsAAX::GetParameterValueFromString(AAX_CParamID iParameterID, double *oValuePtr,
                                                  const AAX_IString &iValueString) const
{
  auto n = this->_parameterMap.find(iParameterID);
  if (n == _parameterMap.end()) return AAX_ERROR_INVALID_PARAMETER_ID;
  if (!oValuePtr) return AAX_ERROR_NULL_ARGUMENT;

  // AAX wants the normalized value here, as the base class returns it
  if (!n->second->textToValue(iValueString.Get(), oValuePtr)) return AAX_ERROR_INVALID_STRING_CONVERSION;
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetParameterStringFromValue(AAX_CParamID iParameterID, double value,
                                                  AAX_IString *valueString, int32_t maxLength) const
{
  auto n = this->_parameterMap.find(iParameterID);
  if (n == _parameterMap.end()) return AAX_ERROR_INVALID_PARAMETER_ID;
  if (!valueString) return AAX_ERROR_NULL_ARGUMENT;

  std::string text;
  if (!n->second->valueToText(value, text)) return AAX_ERROR_INVALID_STRING_CONVERSION;
  // the host has room for maxLength; a negative one sets no limit
  if (maxLength >= 0) truncateUTF8(text, (size_t)maxLength);
  valueString->Set(text.c_str());
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetParameterName(AAX_CParamID iParameterID, AAX_IString *oName) const
{
  auto n = this->_parameterMap.find(iParameterID);
  if (n != _parameterMap.end())
  {
    oName->Set(n->second->fullName().c_str());
    return AAX_SUCCESS;
  }
  *oName = "wrongid?";
  return AAX_ERROR_UNKNOWN_ID;
}

AAX_Result ClapAsAAX::GetParameterNameOfLength(AAX_CParamID iParameterID, AAX_IString *oName,
                                               int32_t iNameLength) const
{
  auto n = this->_parameterMap.find(iParameterID);
  if (n == _parameterMap.end()) return AAX_ERROR_INVALID_STRING_CONVERSION;

  // iNameLength characters or fewer, whatever names the plugin's name yields
  oName->Set(n->second->nameOfLength(iNameLength).c_str());
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::UpdateParameterNormalizedValue(AAX_CParamID iParameterID, double iValue,
                                                     AAX_EUpdateSource iSource)
{
  // this needs to be overridden. The default implementation just stores the value
  // locally, but we need to pass this into the stream

  // and yeah, no timestamps for this, so we get the parameter and pass its ID, cookie and the new value

  auto p = _parameterMap.find(iParameterID);
  if (p == _parameterMap.end()) return AAX_ERROR_INVALID_PARAMETER_ID;
  auto *ptr = p->second.get();

  // Pro Tools confirms every value the plugin posts itself, several blocks later. Handed
  // back, those would drag a control the plugin is still moving, or has just let go, back
  // to older values. An update that equals a post still awaiting its confirmation is taken
  // for that confirmation; whatever else the host changes goes through. While the plugin's
  // gesture runs, every update counts as a confirmation, and outside of one a value the
  // plugin already holds is no news to it either. A read-only parameter takes no changes
  // from the host at all.
  if (!ptr->isReadOnly() && !ptr->takeConfirmation(iValue) && !ptr->_inGesture.load() &&
      !ptr->pluginHolds(iValue))
  {
    if (_paramsToProcess.push(
            {ptr->_clap_param_info.id, ptr->asClapValue(iValue), ptr->_clap_param_info.cookie},
            ptr->_queueSlot))
    {
      ptr->_pluginValue.store(iValue);
      // The plugin's posts that Pro Tools has yet to confirm are older than this. Their
      // confirmations must reach the plugin, or it would keep this value while AAX ends at
      // one of them.
      ptr->confirmAll();
      // the next render takes it; while Pro Tools pauses the plugin, a flush does
      _flushRequested.store(true);
    }
  }

  // AAX's own value and its listeners follow every update, the plugin's own ones included;
  // calling the base class makes sure that things like numParameterChanges are being updated
  return AAX_CEffectParameters::UpdateParameterNormalizedValue(iParameterID, iValue, iSource);
}

static const AAX_CTypeID CLAP_STATE_CHUNK_ID = 'clap';

bool ClapAsAAX::hasClapState() const
{
  // Without clap.state the base class's chunk of the AAX parameter values
  // stands in for it: that still restores every parameter.
  return _plugin && _plugin->_ext._state;
}

AAX_Result ClapAsAAX::GetNumberOfChunks(int32_t *oNumChunks) const
{
  if (!hasClapState()) return AAX_CEffectParameters::GetNumberOfChunks(oNumChunks);

  *oNumChunks = 1;
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetChunkIDFromIndex(int32_t iIndex, AAX_CTypeID *oChunkID) const
{
  if (!hasClapState()) return AAX_CEffectParameters::GetChunkIDFromIndex(iIndex, oChunkID);

  if (iIndex != 0)
  {
    *oChunkID = AAX_CTypeID(0);
    return AAX_ERROR_INVALID_CHUNK_INDEX;
  }

  *oChunkID = CLAP_STATE_CHUNK_ID;
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetChunkSize(AAX_CTypeID iChunkID, uint32_t *oSize) const
{
  if (iChunkID != CLAP_STATE_CHUNK_ID || !hasClapState())
    return AAX_CEffectParameters::GetChunkSize(iChunkID, oSize);

  // This method is invoked every time a chunk is saved, therefore it is possible to have dynamically sized chunks.
  // However, note that each call to GetChunkSize() will correspond to a following call to GetChunk().
  // The chunk provided in GetChunk() must have the same size as the size provided by GetChunkSize().
  // So GetChunk() copies the snapshot taken here, which nothing else writes to.

  std::lock_guard<std::mutex> lock(_chunkLock);
  _savedState.clear();
  _savedStateValid = _plugin->_ext._state->save(_plugin->_plugin, _savedState);
  if (_savedStateValid)
  {
    *oSize = static_cast<uint32_t>(_savedState.size());
    return AAX_SUCCESS;
  }

  return AAX_ERROR_INCORRECT_CHUNK_SIZE;
}

AAX_Result ClapAsAAX::GetChunk(AAX_CTypeID iChunkID, AAX_SPlugInChunk *oChunk) const
{
  // Fills a block of data with chunk information representing the plug-in's current state.

  // By calling this method, the host is requesting information about the current state of the plug-in. The following chunk fields should be explicitly populated in this method. Other fields will be populated by the host.
  //
  // AAX_SPlugInChunk::fData
  // AAX_SPlugInChunk::fVersion
  // AAX_SPlugInChunk::fName (Optional)
  // AAX_SPlugInChunk::fSize (Data size only)

  if (iChunkID != CLAP_STATE_CHUNK_ID || !hasClapState())
    return AAX_CEffectParameters::GetChunk(iChunkID, oChunk);

  std::lock_guard<std::mutex> lock(_chunkLock);
  // the host sized oChunk from GetChunkSize(); without its snapshot there is nothing that fits
  if (!_savedStateValid) return AAX_ERROR_INCORRECT_CHUNK_SIZE;

  oChunk->fVersion = 1;
  // the whole name, zero-padded: fName holds 32 bytes
  static const char chunkName[] = "clap-as-aax-state";
  static_assert(sizeof(chunkName) <= sizeof(oChunk->fName), "chunk name does not fit");
  memset(oChunk->fName, 0, sizeof(oChunk->fName));
  memcpy(oChunk->fName, chunkName, sizeof(chunkName));
  oChunk->fSize = (int32_t)_savedState.size();
  memcpy(oChunk->fData, _savedState.data(), _savedState.size());

  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::SetChunk(AAX_CTypeID iChunkID, const AAX_SPlugInChunk *iChunk)
{
  if (iChunkID != CLAP_STATE_CHUNK_ID || !hasClapState())
    return AAX_CEffectParameters::SetChunk(iChunkID, iChunk);
  if (iChunk->fSize < 0) return AAX_ERROR_MALFORMED_CHUNK;

  std::lock_guard<std::mutex> lock(_chunkLock);
  {
    // clear() moves the reading end, which process() and flush() own under this lock
    ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
    _paramsToProcess.clear();
  }

  auto data = (const uint8_t *)(iChunk->fData);
  _state.setData(data, iChunk->fSize);
  if (_plugin->_ext._state->load(_plugin->_plugin, _state))
  {
    syncParameterValuesFromPlugin();
    return AAX_SUCCESS;
  }
  return AAX_ERROR_MALFORMED_CHUNK;
}

AAX_Result ClapAsAAX::CompareActiveChunk(const AAX_SPlugInChunk *iChunkP, AAX_CBoolean *oIsEqual) const
{
  if (!iChunkP || !oIsEqual) return AAX_ERROR_NULL_ARGUMENT;
  if (iChunkP->fChunkID != CLAP_STATE_CHUNK_ID || !hasClapState())
    return AAX_CEffectParameters::CompareActiveChunk(iChunkP, oIsEqual);

  // The state holds more than the parameters - a preset the plugin loaded
  // from its own browser, for one - so compare all of it.
  std::lock_guard<std::mutex> lock(_chunkLock);
  Clap::StateMemento current;
  if (!_plugin->_ext._state->save(_plugin->_plugin, current))
  {
    // nothing to compare with; like the base class, leave the compare light off
    *oIsEqual = true;
    return AAX_SUCCESS;
  }

  const auto size = current.size();
  *oIsEqual = (iChunkP->fSize >= 0 && (size_t)iChunkP->fSize == size &&
               (size == 0 || memcmp(current.data(), iChunkP->fData, size) == 0));
  return AAX_SUCCESS;
}

AAX_Result ClapAsAAX::GetNumberOfChanges(int32_t *oNumChanges) const
{
  auto result = AAX_CEffectParameters::GetNumberOfChanges(oNumChanges);
  if (result == AAX_SUCCESS)
  {
    // the base class counts the host's parameter changes, _dirtyCount the plugin's mark_dirty()
    *oNumChanges = (int32_t)(((uint32_t)*oNumChanges + _dirtyCount.load()) & 0x7fffffff);
  }
  return result;
}

AAX_Result ClapAsAAX::NotificationReceived(AAX_CTypeID inNotificationType,
                                           const void *inNotificationData,
                                           uint32_t inNotificationDataSize)
{
  // TODO: check for several notifications from the host
  switch (inNotificationType)
  {
    case AAX_eNotificationEvent_SideChainBeingConnected:

      break;
    case AAX_eNotificationEvent_SideChainBeingDisconnected:
      break;
    case AAX_eNotificationEvent_SignalLatencyChanged:
    {
      int32_t newLatency;
      if (_aax_ctrl && _aax_ctrl->GetSignalLatency(&newLatency) == AAX_SUCCESS)
      {
        // from now on, the new latency is active
      }
    }
    break;
    case AAX_eNotificationEvent_TrackNameChanged:
      break;
    case AAX_eNotificationEvent_PresetOpened:
      break;
    case AAX_eNotificationEvent_SessionBeingOpened:
      break;
    case AAX_eNotificationEvent_EnteringOfflineMode:
      setRenderMode(CLAP_RENDER_OFFLINE);
      break;
    case AAX_eNotificationEvent_ExitingOfflineMode:
      setRenderMode(CLAP_RENDER_REALTIME);
      break;
    case AAX_eNotificationEvent_SessionPathChanged:
      break;
    case AAX_eNotificationEvent_MaxViewSizeChanged:
      break;
    default:
      break;
  }
  // but pass on
  return AAX_CEffectParameters::NotificationReceived(inNotificationType, inNotificationData,
                                                     inNotificationDataSize);
}

void ClapAsAAX::setupWrapperSpecifics(const clap_plugin_t *plugin)
{
  // nothing for AAX yet
}

void ClapAsAAX::setupAudioBusses(const clap_plugin_t *plugin,
                                 const clap_plugin_audio_ports_t *audioports)
{
  // the busses are already declared by the stem configuration of the instance
  // any further setup does happen in the AAXProcessAdapter
}

void ClapAsAAX::setupMIDIBusses(const clap_plugin_t *plugin, const clap_plugin_note_ports_t *noteports)
{
  // by the rule the descriptor registered the MIDI nodes with
  CLAPAAX::plugin_bus_info_t info;
  CLAPAAX::getMidiNodes(CLAPAAX::getAAXInfo(_library, plugin->desc->id), plugin, noteports, info);
  _midi.inputNode = info.has_midi_in;
  _midi.outputNode = info.has_midi_out;
  _midi.portIndex = info.midi_in_port_index;
  _midi.dialect = info.midi_in_dialect;
  _midi.portSupportsMidi = info.midi_in_supports_midi;
  if (_midi.outputNode) _midiState.output.reserve();
}

// The name a parameter is shown with: its module path, then its own name.
static std::string parameterName(const clap_param_info_t &info)
{
  std::string paramname;

  if (info.module[0])
  {
    // ignore leading '/'
    if (info.module[0] == '/')
      paramname = info.module + 1;
    else
      paramname = info.module;

    paramname.push_back('/');
  }
  paramname.append(info.name);
  return paramname;
}

static std::vector<AAX_CString> shortNames(const std::string &name)
{
  std::vector<AAX_CString> names;
  for (const auto &n : generateShortStrings(name))
  {
    names.emplace_back(n);
  }
  return names;
}

void ClapAsAAX::setupParameters(const clap_plugin_t *plugin, const clap_plugin_params_t *params)
{
  if (!params) return;

  auto numparams = params->count(plugin);
  _paramsToProcess.init(numparams * 4, numparams);

  {
    // what the parameters' string conversions call
    std::lock_guard<std::recursive_mutex> lock(_pluginAccess->lock);
    _pluginAccess->plugin = _plugin.get();
    _pluginAccess->params = params;
  }

  bool hasMasterBypass = false;
  for (decltype(numparams) i = 0; i < numparams; ++i)
  {
    clap_param_info info;
    if (params->get_info(plugin, i, &info))
    {
      // Pro Tools' bypass button drives the parameter that has the SDK's master bypass id
      // (AAX_CEffectParameters::GetMasterBypassParameter()); the first bypass gets it, even
      // a hidden one, which a plugin may hide because the host has a button for it.
      const bool isMasterBypass = (info.flags & CLAP_PARAM_IS_BYPASS) && !hasMasterBypass;
      if ((info.flags & CLAP_PARAM_IS_HIDDEN) && !isMasterBypass) continue;

      const std::string paramname = parameterName(info);

      std::string id;
      if (isMasterBypass)
      {
        id = cDefaultMasterBypassID;
        hasMasterBypass = true;
      }
      else
      {
        id = createAAXId(info.id);
      }

      auto wrappedParam = std::make_shared<AAXWrappedParameterInfo_t>(_pluginAccess, info, id);
      wrappedParam->_queueSlot = i;
      _paramsToProcess.setSlot(i, info.id, info.cookie);
      wrappedParam->setNames(shortNames(paramname));

      // now to the lookup maps
      _parameterMap[id] = wrappedParam;
      _parameterMapCLAP[info.id] = wrappedParam;

      auto p = new AAX_CParameter<double>(
          _parameterMap[id]->_aax_identifier.c_str(), AAX_CString(paramname),
          wrappedParam->asAAXValue(info.default_value), AAX_CLinearTaperDelegate<double>(0, 1),
          AAX_ClapParamDisplayDelegate(wrappedParam), wrappedParam->isAutomatable());
      if (wrappedParam->isStepped())
      {
        // a discrete parameter jumps between automation breakpoints instead of ramping
        // through the values in between
        p->SetType(AAX_eParameterType_Discrete);
        p->SetNumberOfSteps(wrappedParam->stepCount());
      }
      mParameterManager.AddParameter(p);

      // get the index and store it for fast retrieval
      wrappedParam->_paramAAXIndex = mParameterManager.GetParameterIndex(id.c_str());
    }
  }
  AAX_ASSERT(_activated == false);
}

void ClapAsAAX::param_rescan(clap_param_rescan_flags flags)
{
  // AAX cannot add or remove parameters at runtime, so ALL refreshes the ones there are.
  // A rescan before setupParameters() (from the plugin's init()) finds none of them.
  if (!_plugin || !_plugin->_ext._params) return;
  const bool all = (flags & CLAP_PARAM_RESCAN_ALL) != 0;

  if (all || (flags & CLAP_PARAM_RESCAN_INFO))
  {
    // a name or module changed
    auto *ext = _plugin->_ext._params;
    const uint32_t count = ext->count(_plugin->_plugin);
    for (uint32_t i = 0; i < count; ++i)
    {
      clap_param_info_t info;
      if (!ext->get_info(_plugin->_plugin, i, &info)) continue;

      auto it = _parameterMapCLAP.find(info.id);
      if (it == _parameterMapCLAP.end()) continue;

      auto &wrapped = *it->second;
      const std::string name = parameterName(info);
      if (name == wrapped.fullName()) continue;

      // SetName() tells the host, which then asks for the names again
      wrapped.setNames(shortNames(name));
      if (auto *param = mParameterManager.GetParameter(wrapped._paramAAXIndex))
      {
        param->SetName(AAX_CString(name));
      }
    }
  }

  if (all || (flags & CLAP_PARAM_RESCAN_TEXT))
  {
    // The value texts are not cached, the host asks whenever it shows one. Posting the
    // current values makes its views ask again, as AAX_CParameter does when its display
    // delegate changes. Ahead of a value sync, so that the newer values are posted last.
    if (auto *delegate = AutomationDelegate())
    {
      for (auto &p : _parameterMapCLAP)
      {
        if (auto *param = mParameterManager.GetParameter(p.second->_paramAAXIndex))
        {
          delegate->PostCurrentValue(param->Identifier(), param->GetNormalizedValue());
        }
      }
    }
  }

  if (all || (flags & CLAP_PARAM_RESCAN_VALUES))
  {
    syncParameterValuesFromPlugin();
  }
}

void ClapAsAAX::syncParameterValuesFromPlugin()
{
  if (!_plugin || !_plugin->_ext._params) return;
  auto *ext = _plugin->_ext._params;

  for (auto &p : _parameterMapCLAP)
  {
    auto *info = p.second.get();
    double value;
    if (!ext->get_value(_plugin->_plugin, info->_clap_param_info.id, &value)) continue;

    const double normalized = info->asAAXValue(value);
    // as in onPerformEdit(): the host's confirmation is then no news to the plugin
    info->_pluginValue.store(normalized);

    // Only the values that moved. Each set touches the parameter, as the SDK's own
    // AAX_CEffectParameters::SetChunk() does when it restores values.
    auto *param = mParameterManager.GetParameter(info->_paramAAXIndex);
    if (param && !info->sameValue(param->GetNormalizedValue(), normalized))
    {
      info->notePosted(normalized);
      param->SetNormalizedValue(normalized);
    }
  }
}

void ClapAsAAX::param_clear(clap_id /*param*/, clap_param_clear_flags /*flags*/)
{
  // AAX provides no mechanism to clear automation or modulation data for a
  // specific parameter programmatically. Nothing to do.
}

void ClapAsAAX::param_request_flush()
{
  // Signal onIdle() to call the params flush extension on the next main-thread tick.
  _flushRequested.store(true);
}

bool ClapAsAAX::gui_can_resize()
{
  if (!_plugin) return false;

  auto g = _plugin->_ext._gui;
  if (!g) return false;

  auto res = g->can_resize(_plugin->_plugin);
  return res;
}

bool ClapAsAAX::gui_request_resize(uint32_t width, uint32_t height)
{
  // GUIs of 65536 pixels and more are not supported
  if (width > 0xffff || height > 0xffff) return false;

  // CLAP allows the request on any thread, the view only on the main thread: there it is
  // answered later, and true only says that it was taken, as for the VST3 wrapper
  if (_plugin && !_plugin->is_main_thread())
  {
    _guiResizeRequest.store((width << 16) | height);
    return true;
  }

  if (this->_aax_view)
  {
    if (this->_aax_view->setWindowSize(width, height))
    {
      return true;
    }
  }
  return false;
}

bool ClapAsAAX::gui_request_show()
{
  return false;
}

bool ClapAsAAX::gui_request_hide()
{
  return false;
}

void ClapAsAAX::latency_changed()
{
  if (!_plugin || !_plugin->_ext._latency || !_aax_ctrl) return;
  // activatePlugin() publishes again only what differs from _latency
  _latency = _plugin->_ext._latency->get(_plugin->_plugin);
  _aax_ctrl->SetSignalLatency(_latency);
  // will be signalled from the host with a latency notification
  // see AAX_eNotificationEvent_SignalLatencyChanged
}

void ClapAsAAX::tail_changed()
{
  // no equivalent tO AAX
}

void ClapAsAAX::mark_dirty()
{
  // Pro Tools asks CompareActiveChunk() once the change count moves.
  // mNumPlugInChanges is a plain int the base class updates on the host's
  // threads, so the plugin's changes are counted apart, see GetNumberOfChanges().
  _dirtyCount.fetch_add(1);
}

void ClapAsAAX::restartPlugin()
{
  // AAX has no restart of its own; onIdle() deactivates and reactivates the
  // plugin on the main thread.
  _restartRequested.store(true);
}

void ClapAsAAX::request_process()
{
  // AAX has no host-facing way to ask for processing to start. The next render clears
  // this; while Pro Tools renders none, onIdle() flushes, so a plugin woken by something
  // other than audio can still exchange its parameter events.
  _flushRequested.store(true);
}

bool ClapAsAAX::register_timer(uint32_t period_ms, clap_id *timer_id)
{
  // the idle tick that fires the timers runs every 10-20 ms; clamp to 30 ms as the VST3 wrapper does
  if (period_ms < 30) period_ms = 30;

  auto now = os::getTickInMS();

  // Reuse an existing slot if one is free.
  for (size_t i = 0; i < _timerObjects.size(); ++i)
  {
    auto &to = _timerObjects[i];
    if (to.period_ms == 0)
    {
      to.timer_id = static_cast<clap_id>(i + 1000);
      to.period_ms = period_ms;
      to.nexttick = now + period_ms;
      *timer_id = to.timer_id;
      return true;
    }
  }

  // No free slot — create a new one.
  auto newid = static_cast<clap_id>(_timerObjects.size() + 1000);
  _timerObjects.push_back({period_ms, now + period_ms, newid});
  *timer_id = newid;
  return true;
}

bool ClapAsAAX::unregister_timer(clap_id timer_id)
{
  for (auto &to : _timerObjects)
  {
    if (to.timer_id == timer_id)
    {
      to.period_ms = 0;
      to.nexttick = 0;
      return true;
    }
  }
  return false;
}

bool ClapAsAAX::track_info_get(clap_track_info_t *info)
{
  return false;
}

const char *ClapAsAAX::host_get_name()
{
  if (!_underlying_hostname.empty()) _wrapper_hostname = _underlying_hostname + " (CLAP-as-AAX)";
  return _wrapper_hostname.c_str();
}

bool ClapAsAAX::supportsContextMenu() const
{
  return false;
}

bool ClapAsAAX::context_menu_populate(const clap_context_menu_target_t *target,
                                      const clap_context_menu_builder_t *builder)
{
  return false;
}

bool ClapAsAAX::context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id)
{
  return false;
}

bool ClapAsAAX::context_menu_can_popup()
{
  return false;
}

bool ClapAsAAX::context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index,
                                   int32_t x, int32_t y)
{
  return false;
}

void ClapAsAAX::request_callback()
{
  _wants_on_main_thread.store(true);
}

void ClapAsAAX::onIdle()
{
  // A plugin callback below may run a modal loop, which ticks this again.
  if (!_plugin || _inIdle) return;
  _inIdle = true;

  applyRenderMode();

  if (_flushRequested.exchange(false))
  {
    // Never next to process(). A render that is running now does not
    // necessarily carry everything, so ask again on the next tick.
    std::unique_lock<ClapWrapper::detail::shared::SpinLock> lock(_processOrFlushLock, std::try_to_lock);
    if (!lock.owns_lock())
    {
      _flushRequested.store(true);
    }
    else if (_processAdapter)
    {
      // an active plugin is flushed on the audio thread, which this stands in for
      auto fo = _activated ? _plugin->AlwaysAudioThread() : _plugin->AlwaysMainThread();
      _processAdapter->flush();
    }
  }

  // process requests etc. on mainthread etc.
  if (_wants_on_main_thread.exchange(false))
  {
    // this IS the main thread
    auto fo = _plugin->AlwaysMainThread();
    _plugin->_plugin->on_main_thread(_plugin->_plugin);
  }

  restartIfRequested();

  if ([[maybe_unused]] const uint32_t lost = _lostMidi.exchange(0))
  {
    LOGINFO("{} MIDI input events did not fit", lost);
  }

  if (auto size = _guiResizeRequest.exchange(kNoResizeRequest); size != kNoResizeRequest)
  {
    // a refused size is not reverted with set_size(), as in the VST3 wrapper
    if (_aax_view) _aax_view->setWindowSize(size >> 16, size & 0xffff);
  }

  // CLAP timers are main-thread, and _timerObjects is only touched here and by
  // register_timer()/unregister_timer(), which are main-thread too
  if (_plugin->_ext._timer)
  {
    auto now = os::getTickInMS();
    // by index: on_timer() may register a timer and grow the vector
    for (size_t i = 0; i < _timerObjects.size(); ++i)
    {
      if (_timerObjects[i].period_ms > 0 && _timerObjects[i].nexttick <= now)
      {
        _timerObjects[i].nexttick = now + _timerObjects[i].period_ms;
        _plugin->_ext._timer->on_timer(_plugin->_plugin, _timerObjects[i].timer_id);
      }
    }
  }

  _inIdle = false;
}

bool ClapAsAAX::activatePlugin()
{
  if (!_plugin) return false;

  if (!_activated)
  {
    _gesturedparameters.reserve(8192);

    // For a pure-MIDI CLAP (no audio ports) the AAX component still carries a
    // placeholder Mono/Stereo audio bus (see getAvailableBusConfigs); capture
    // its channel counts from the negotiated stem format so the process adapter
    // can pass that audio through. Zero for normal audio plugins.
    uint32_t placeholderInChannels = 0, placeholderOutChannels = 0;
    auto ext_audio = _plugin->_ext._audioports;
    uint32_t clapInPorts = ext_audio ? ext_audio->count(_plugin->_plugin, true) : 0;
    uint32_t clapOutPorts = ext_audio ? ext_audio->count(_plugin->_plugin, false) : 0;
    if (clapInPorts == 0 && clapOutPorts == 0 && _aax_ctrl)
    {
      AAX_EStemFormat stem_in = AAX_eStemFormat_None, stem_out = AAX_eStemFormat_None;
      _aax_ctrl->GetInputStemFormat(&stem_in);
      _aax_ctrl->GetOutputStemFormat(&stem_out);
      placeholderInChannels = (uint32_t)AAX_STEM_FORMAT_CHANNEL_COUNT(stem_in);
      placeholderOutChannels = (uint32_t)AAX_STEM_FORMAT_CHANNEL_COUNT(stem_out);
    }

    auto adapter = std::make_unique<AAXProcessAdapter>();
    adapter->setupProcessing(_plugin->_plugin, _plugin->getSampleRate(), _plugin->_ext._params,
                             _plugin->_ext._audioports, this, _gesturedparameters, _paramsToProcess,
                             _midi, _midiState, placeholderInChannels, placeholderOutChannels,
                             _aax_ctrl);
    {
      // process() renders and silences through the adapter, so on a restart it
      // is replaced between two renders
      ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
      _processAdapter.swap(adapter);
    }
    adapter.reset();  // the previous one, not under the lock a render waits for

    // Latch on the plugin's answer, not ahead of it: CLAP forbids deactivate()
    // on a plugin that never activated, and _activated is what deactivatePlugin()
    // and the destructor decide that from. The adapter stays: Pro Tools renders
    // the instance whatever this returns, and process() needs the adapter to know
    // the channel layout it has to silence. onIdle() may still flush through it,
    // which is legal on a deactivated plugin and runs on the main thread.
    _activated = _plugin->activate();
    if (!_activated)
    {
      LOGINFO("[ERROR] Plugin activate() failed; plugin remains deactivated");
      return false;
    }

    // pass latency when activated; a plugin without clap.latency has none
    auto scope = _plugin->AlwaysMainThread();
    auto newlatency = _plugin->_ext._latency ? _plugin->_ext._latency->get(_plugin->_plugin) : 0;
    if (newlatency != _latency)
    {
      _latency = newlatency;
      _aax_ctrl->SetSignalLatency(_latency);
    }
  }
  return _activated;
}

void ClapAsAAX::deactivatePlugin()
{
  if (_activated)
  {
    _activated = false;
    _plugin->deactivate();
    // the adapter stays: process() silences through it until an activation replaces it
  }
  releaseOpenGestures();
}

void ClapAsAAX::startProcessing()
{
  // CLAP only allows start_processing() on an active plugin, and activatePlugin()
  // can now legitimately have left it deactivated.
  if (!_activated) return;

  // [audio-thread]: in its stead, between two renders of this instance
  ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
  if (!_processing)
  {
    // Latch the flag on the plugin's answer, not ahead of it. CLAP is explicit
    // that a false return means processing did not start: process() must not be
    // called, and the stop_processing() that stopProcessing() would pair with it
    // must not happen either. Leaving the flag clear also lets a later
    // startProcessing() ask again instead of short-circuiting on a state the
    // plugin never reached.
    _processing = _plugin->start_processing();
  }
}

void ClapAsAAX::stopProcessing()
{
  // [audio-thread]: in its stead, between two renders of this instance
  ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
  if (_processing)
  {
    _processing = false;
    _plugin->stop_processing();
  }
  // also of a plugin that was not processing: it can send notes from a parameter flush
  _midiState.output.endAllNotes();
}

namespace
{
// counts the instance init calls under way on the thread that holds _lifecycleLock
struct InitCallScope
{
  int &depth;
  explicit InitCallScope(int &d) : depth(d)
  {
    ++depth;
  }
  ~InitCallScope()
  {
    --depth;
  }
};
}  // namespace

bool ClapAsAAX::addInstance()
{
  std::lock_guard<std::recursive_mutex> lifecycle(_lifecycleLock);
  InitCallScope scope(_initCallDepth);
  // A plugin that refuses to activate must not be asked to start processing.
  if (!activatePlugin()) return false;
  startProcessing();
  return true;
}

void ClapAsAAX::removeInstance()
{
  std::lock_guard<std::recursive_mutex> lifecycle(_lifecycleLock);
  InitCallScope scope(_initCallDepth);
  stopProcessing();
  deactivatePlugin();
}

void ClapAsAAX::resetInstance()
{
  // Never waits: a plugin whose activation is being changed right now -
  // anywhere - comes out of that with fresh state anyway.
  std::unique_lock<std::recursive_mutex> lifecycle(_lifecycleLock, std::try_to_lock);
  if (!lifecycle.owns_lock() || _initCallDepth > 0 || !_activated) return;
  InitCallScope scope(_initCallDepth);

  // [audio-thread & active]: in its stead, between two renders of this instance
  ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);
  _plugin->reset();
  _midiState.output.endAllNotes();
  // bend and pressure stay: the host's controllers have not moved, and it does not send them again
}

void ClapAsAAX::setRenderMode(clap_plugin_render_mode mode)
{
  _renderMode.store(mode);
  _renderModePending.store(true);
  // clap.render is [main-thread]; a notification on another thread leaves it to onIdle()
  if (_plugin && _plugin->is_main_thread()) applyRenderMode();
}

void ClapAsAAX::applyRenderMode()
{
  if (!_renderModePending.exchange(false)) return;
  if (_plugin && _plugin->_ext._render) _plugin->_ext._render->set(_plugin->_plugin, _renderMode.load());
}

void ClapAsAAX::restartIfRequested()
{
  if (!_restartRequested.exchange(false)) return;

  // Not while an instance init call is busy with the plugin, on another thread
  // or - when the plugin runs a modal loop in there - further up this one.
  std::unique_lock<std::recursive_mutex> lifecycle(_lifecycleLock, std::try_to_lock);
  if (!lifecycle.owns_lock() || _initCallDepth > 0)
  {
    _restartRequested.store(true);
    return;
  }

  // A plugin that is not active has nothing to restart: its next activation
  // picks the change up.
  if (!_activated) return;

  // Pro Tools goes on rendering the instance meanwhile, and process() answers
  // with silence until the plugin processes again.
  stopProcessing();
  deactivatePlugin();
  if (activatePlugin())
  {
    startProcessing();
  }
}

// The three edit callbacks run on the audio thread (from process() or a flush in its stead),
// while the host confirms on its own threads: they share only the atomics of the parameter.
// A parameter can be missing in AAX's manager once the host has uninitialized the effect.

void ClapAsAAX::onBeginEdit(clap_id id)
{
  auto p = _parameterMapCLAP.find(id);
  if (p == _parameterMapCLAP.end()) return;

  // a second begin without an end would leave a touch behind that no release ends
  if (p->second->_inGesture.exchange(true)) return;
  if (auto *param = mParameterManager.GetParameter(p->second->_paramAAXIndex)) param->Touch();
}

void ClapAsAAX::onPerformEdit(const clap_event_param_value_t *value)
{
  auto p = _parameterMapCLAP.find(value->param_id);
  if (p == _parameterMapCLAP.end()) return;

  auto *info = p->second.get();
  const double normalized = info->asAAXValue(value->value);
  // before the post: the host may confirm before SetNormalizedValue() returns
  info->_pluginValue.store(normalized);
  if (auto *param = mParameterManager.GetParameter(info->_paramAAXIndex))
  {
    info->notePosted(normalized);
    param->SetNormalizedValue(normalized);
  }
}

void ClapAsAAX::onEndEdit(clap_id id)
{
  auto p = _parameterMapCLAP.find(id);
  if (p == _parameterMapCLAP.end()) return;

  if (!p->second->_inGesture.exchange(false)) return;
  if (auto *param = mParameterManager.GetParameter(p->second->_paramAAXIndex)) param->Release();
}

void ClapAsAAX::releaseOpenGestures()
{
  // A plugin deactivated in the middle of a gesture never sends its end. Pro Tools would
  // keep the parameter touched, and every host change to it would be taken for a
  // confirmation of the plugin's own edits.
  for (auto &p : _parameterMapCLAP)
  {
    if (!p.second->_inGesture.exchange(false)) continue;
    if (auto *param = mParameterManager.GetParameter(p.second->_paramAAXIndex)) param->Release();
  }
}
