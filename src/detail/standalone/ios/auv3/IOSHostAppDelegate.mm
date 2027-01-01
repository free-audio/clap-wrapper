/*
    IOSHostAppDelegate.mm

    The iOS counterpart to macOS's AUv3HostAppDelegate. Instantiates the
    embedded AUv3 plugin in-process and embeds its view controller as the
    root of the host app's window.

    Why not the usual AVAudioUnitComponentManager / AVAudioUnit
    instantiateWithComponentDescription: flow? On iOS 18+ the process-local
    AudioComponent catalog hides third-party AUv3 extensions from every
    host except GarageBand-class Apple-blessed ones — even for the host's
    own embedded .appex. componentsMatchingDescription and the lower-level
    AudioComponentFindNext both return 0 third-party matches. Instead we
    statically link the AUv3 wrapper runtime and its generated factory
    class into the host (via wrap_auv3_standalone_ios.cmake) and
    instantiate the factory as ObjC directly, bypassing the registry. The
    same .appex is still produced and still works in external hosts that
    don't hit the sandbox (GarageBand, AUM, etc.).

    AU identity + factory class name are baked in at compile time via
    -DAU_TYPE_STR=... and -DAUV3_FACTORY_CLASS_NAME_STR=... set by the
    CMake wrapper function.
*/

#import "IOSHostAppDelegate.h"
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMIDI/CoreMIDI.h>
#include <memory>

#include "../../auv3_host_midi.h"

static OSType FourCCFromString(const char *s)
{
  if (!s || strlen(s) < 4) return 0;
  return ((OSType)(unsigned char)s[0] << 24) | ((OSType)(unsigned char)s[1] << 16) |
         ((OSType)(unsigned char)s[2] << 8) | (OSType)(unsigned char)s[3];
}

#ifndef AU_TYPE_STR
#define AU_TYPE_STR "aumu"
#endif
#ifndef AU_SUBTYPE_STR
#define AU_SUBTYPE_STR "none"
#endif
#ifndef AU_MANUFACTURER_STR
#define AU_MANUFACTURER_STR "none"
#endif
#ifndef AUV3_FACTORY_CLASS_NAME_STR
#define AUV3_FACTORY_CLASS_NAME_STR ""
#endif

@interface IOSHostViewController : UIViewController
{
  // C++ ivars — not expressible through @property.
  std::unique_ptr<free_audio::auv3_host::MIDIInput> _midiInput;
  std::unique_ptr<free_audio::auv3_host::MIDIOutput> _midiOutput;
}
@property(nonatomic, strong) AUAudioUnit *audioUnit;
@property(nonatomic, strong) UIViewController *pluginViewController;
@property(nonatomic, strong) UILabel *statusLabel;
@property(nonatomic, strong) AVAudioEngine *audioEngine;
@property(nonatomic, strong) NSMutableArray<AVAudioSourceNode *> *auSourceNodes;
@property(nonatomic, assign) MIDIClientRef midiClient;
@end

@implementation IOSHostViewController

- (void)viewDidLoad
{
  [super viewDidLoad];
  self.view.backgroundColor = [UIColor systemBackgroundColor];

  self.statusLabel = [[UILabel alloc] init];
  self.statusLabel.translatesAutoresizingMaskIntoConstraints = NO;
  self.statusLabel.text = @"Loading AUv3…";
  self.statusLabel.textAlignment = NSTextAlignmentCenter;
  self.statusLabel.numberOfLines = 0;
  [self.view addSubview:self.statusLabel];
  [NSLayoutConstraint activateConstraints:@[
    [self.statusLabel.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
    [self.statusLabel.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
    [self.statusLabel.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor constant:20],
    [self.statusLabel.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor constant:-20],
  ]];

  [self instantiateAU];
}

- (void)setStatus:(NSString *)msg
{
  self.statusLabel.text = msg;
  NSLog(@"[ios-host] %@", msg);
}

- (void)instantiateAU
{
  // Look up the factory class statically linked into our binary. The
  // name comes from target_add_auv3_standalone_ios_wrapper's MD5 of the
  // manufacturer+subtype codes — identical to what wrap_auv3.cmake uses
  // for the .appex, so the class symbol is the same.
  NSString *factoryName = @AUV3_FACTORY_CLASS_NAME_STR;
  if (factoryName.length == 0)
  {
    [self setStatus:@"No factory class name was compiled into the host. "
                    @"Check target_add_auv3_standalone_ios_wrapper CMake integration."];
    return;
  }
  Class factoryClass = NSClassFromString(factoryName);
  if (!factoryClass)
  {
    [self setStatus:[NSString stringWithFormat:
                                  @"Factory class %@ is not linked into this binary. "
                                   "The AUv3 wrapper sources must be compiled into the host target.",
                                  factoryName]];
    return;
  }
  if (![factoryClass conformsToProtocol:@protocol(AUAudioUnitFactory)])
  {
    [self setStatus:[NSString
                        stringWithFormat:@"%@ does not conform to AUAudioUnitFactory.", factoryName]];
    return;
  }

  AudioComponentDescription desc = {};
  desc.componentType = FourCCFromString(AU_TYPE_STR);
  desc.componentSubType = FourCCFromString(AU_SUBTYPE_STR);
  desc.componentManufacturer = FourCCFromString(AU_MANUFACTURER_STR);

  // The factory class IS an AUViewController subclass that conforms to
  // AUAudioUnitFactory — alloc/init is safe without an NSExtensionContext;
  // beginRequestWithExtensionContext: is only invoked by the extension
  // runtime when the VC is hosted out-of-process.
  id<AUAudioUnitFactory> factory = [[factoryClass alloc] init];
  NSError *err = nil;
  AUAudioUnit *au = [factory createAudioUnitWithComponentDescription:desc error:&err];
  if (!au)
  {
    [self setStatus:[NSString stringWithFormat:@"AU creation failed: %@",
                                               err ? err.localizedDescription : @"unknown error"]];
    return;
  }
  self.audioUnit = au;
  self.pluginViewController = (UIViewController *)factory;

  // MIDI client + input port + connections, and a virtual source for the AU's
  // output, which buildEngineGraph connects.
  [self setupMIDI];

  // Audio graph setup. Routes the AU's render output to the system mixer
  // so notes actually produce sound. Effects (aufx) aren't currently
  // wired for input — this iOS host is an instrument host for the
  // common case (aumu / aufg). Kept simple on purpose.
  [self configureAudioSession];
  [self registerSessionObservers];
  [self buildEngineGraph];

  [self embedPluginVC:self.pluginViewController];
}

- (void)setupMIDI
{
  // An AU only accepts MIDI if it exposes scheduleMIDIEventBlock; pure
  // audio effects return nil here. aumu/aumi instruments set it.
  AUScheduleMIDIEventBlock schedule = self.audioUnit.scheduleMIDIEventBlock;
  // Without MIDI output ports there is no virtual source either, which would
  // be a phantom in the MIDI routing UI of other apps.
  const BOOL hasOutput = self.audioUnit.MIDIOutputNames.count > 0;
  if (!schedule && !hasOutput)
  {
    NSLog(@"[ios-host] AU has no MIDI");
    return;
  }

  MIDIClientRef client = 0;
  // MIDIClientCreateWithBlock (iOS 9+) is preferred over the C-callback
  // MIDIClientCreate because it lets us react to topology changes
  // (new USB keyboard plugged in after launch) inline.
  __weak typeof(self) weakSelf = self;
  OSStatus st = MIDIClientCreateWithBlock(CFSTR("ClapWrapperIOSStandalone"), &client,
                                          ^(const MIDINotification *message) {
                                            if (message->messageID == kMIDIMsgSetupChanged)
                                              // this may be any thread
                                              dispatch_async(dispatch_get_main_queue(), ^{
                                                [weakSelf connectAllMIDISources];
                                              });
                                          });
  if (st != noErr)
  {
    NSLog(@"[ios-host] MIDIClientCreateWithBlock failed: %d", (int)st);
    return;
  }
  self.midiClient = client;

  if (hasOutput) [self setupMIDIOutput];

  if (schedule)
  {
    _midiInput = std::make_unique<free_audio::auv3_host::MIDIInput>();
    st = _midiInput->open(client, schedule);
    if (st != noErr)
    {
      NSLog(@"[ios-host] MIDIInputPortCreate failed: %d", (int)st);
      _midiInput.reset();
    }
    [self connectAllMIDISources];
  }
}

- (void)connectAllMIDISources
{
  if (!_midiInput) return;
  const size_t count = _midiInput->connectAll(_midiOutput ? _midiOutput->source() : 0);
  NSLog(@"[ios-host] MIDI connected to %lu source(s)", (unsigned long)count);
}

- (void)setupMIDIOutput
{
  NSString *displayName = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleDisplayName"];
  if (displayName.length == 0)
    displayName = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleName"];
  if (displayName.length == 0) displayName = @"Clap Wrapper";
  NSString *sourceName = [NSString stringWithFormat:@"%@ Out", displayName];

  _midiOutput = std::make_unique<free_audio::auv3_host::MIDIOutput>();
  const OSStatus st = _midiOutput->open(self.midiClient, sourceName);
  if (st != noErr)
  {
    NSLog(@"[ios-host] MIDISourceCreate failed: %d", (int)st);
    _midiOutput.reset();
    return;
  }
  NSLog(@"[ios-host] MIDI-out: virtual source \"%@\" ready (%lu port(s) advertised)", sourceName,
        (unsigned long)self.audioUnit.MIDIOutputNames.count);
}

- (void)dealloc
{
  [[NSNotificationCenter defaultCenter] removeObserver:self];
  _midiInput.reset();
  _midiOutput.reset();
  if (_midiClient) MIDIClientDispose(_midiClient);
}

// Audio graph setup is split into three pieces so we can rebuild the engine
// half independently when the hardware sample rate changes (route change,
// AirPlay handoff, post-interruption rate flip): configure session once,
// rebuild engine + AU render resources whenever rate moves.
- (void)configureAudioSession
{
  NSError *err = nil;
  AVAudioSession *session = [AVAudioSession sharedInstance];
  [session setCategory:AVAudioSessionCategoryPlayback error:&err];
  if (err) NSLog(@"[ios-host] AVAudioSession setCategory: %@", err);
  err = nil;

  // Request a 256-frame I/O buffer for snappier note response. iOS
  // rounds to its nearest supported size (typically powers of two
  // between 64 and 4096); the actual value is read back after
  // setActive:. Must be set BEFORE activation for the hardware to
  // honor it on this session.
  const AVAudioFrameCount preferredFrames = 256;
  double rateForPrefs = session.sampleRate > 0 ? session.sampleRate : 48000.0;
  [session setPreferredIOBufferDuration:((double)preferredFrames / rateForPrefs) error:&err];
  if (err) NSLog(@"[ios-host] setPreferredIOBufferDuration: %@", err);
  err = nil;

  [session setActive:YES error:&err];
  if (err) NSLog(@"[ios-host] AVAudioSession setActive: %@", err);

  NSLog(@"[ios-host] audio session: sampleRate=%.0f ioBuffer=%.3fms (~%.0f frames)", session.sampleRate,
        session.IOBufferDuration * 1000.0, session.IOBufferDuration * session.sampleRate);
}

- (void)buildEngineGraph
{
  NSError *err = nil;
  AVAudioSession *session = [AVAudioSession sharedInstance];

  // Pin every output bus to a stereo float32 format at the session's
  // current hardware rate. An AUv3 instrument's default is often mono
  // or a hardware-defined format that doesn't line up with what the
  // engine's mainMixer wants. For multi-output plugins (main + aux,
  // multi-stems) we mix all busses into the single mainMixer here —
  // a richer host with per-bus routing UI would split them.
  //
  // Input busses (side-chain, audio-in for effects) are intentionally
  // left unwired: the standalone has no UI for picking an input source
  // (mic, file, inter-app), and silently feeding them with the system
  // mic on every effect launch would surprise users. Effect-host work
  // is a separate scope.
  double sr = session.sampleRate > 0 ? session.sampleRate : 48000.0;
  AVAudioFormat *stereoFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:sr channels:2];
  NSUInteger outBusCount = self.audioUnit.outputBusses.count;
  if (outBusCount == 0) NSLog(@"[ios-host] AU declares no output busses — rendering it for its MIDI");
  for (NSUInteger i = 0; i < outBusCount; ++i)
  {
    AUAudioUnitBus *bus = self.audioUnit.outputBusses[i];
    if (![bus setFormat:stereoFmt error:&err])
      NSLog(@"[ios-host] outputBus[%lu] setFormat: %@", (unsigned long)i, err);
    err = nil;
  }

  // AVAudioEngine can ask the source node for fairly large blocks; the
  // AU must accept at least that frame count or render fails. 4096 is
  // comfortably above any iOS session buffer size we're likely to see.
  self.audioUnit.maximumFramesToRender = 4096;

  // The framework forgets the block whenever render resources are released.
  if (_midiOutput) self.audioUnit.MIDIOutputEventBlock = _midiOutput->block();

  if (![self.audioUnit allocateRenderResourcesAndReturnError:&err])
  {
    NSLog(@"[ios-host] allocateRenderResources failed: %@", err);
    return;
  }

  self.audioEngine = [[AVAudioEngine alloc] init];
  self.auSourceNodes = [NSMutableArray arrayWithCapacity:outBusCount];

  // One node per output bus. An AU without any still needs one that renders it.
  for (NSUInteger i = 0; i < MAX(outBusCount, (NSUInteger)1); ++i)
  {
    AVAudioFormat *auFormat = i < outBusCount ? self.audioUnit.outputBusses[i].format : stereoFmt;
    AVAudioSourceNode *srcNode = free_audio::auv3_host::makeSourceNode(self.audioUnit, i, auFormat);
    [self.audioEngine attachNode:srcNode];
    [self.audioEngine connect:srcNode to:self.audioEngine.mainMixerNode format:auFormat];
    [self.auSourceNodes addObject:srcNode];
  }

  if (![self.audioEngine startAndReturnError:&err]) NSLog(@"[ios-host] AVAudioEngine start: %@", err);
}

- (void)tearDownEngineGraph
{
  if (self.audioEngine.isRunning) [self.audioEngine stop];
  for (AVAudioSourceNode *node in self.auSourceNodes) [self.audioEngine detachNode:node];
  self.auSourceNodes = nil;
  self.audioEngine = nil;
  [self.audioUnit deallocateRenderResources];
}

// Notification observers for AVAudioSession interruption + route change and
// for app lifecycle. Without these the standalone host loses audio on phone
// calls / Siri / AirPods unplug, and never recovers.
- (void)registerSessionObservers
{
  NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
  [nc addObserver:self
         selector:@selector(handleInterruption:)
             name:AVAudioSessionInterruptionNotification
           object:nil];
  [nc addObserver:self
         selector:@selector(handleRouteChange:)
             name:AVAudioSessionRouteChangeNotification
           object:nil];
  [nc addObserver:self
         selector:@selector(handleAppDidBecomeActive:)
             name:UIApplicationDidBecomeActiveNotification
           object:nil];
  [nc addObserver:self
         selector:@selector(handleAppWillTerminate:)
             name:UIApplicationWillTerminateNotification
           object:nil];
}

- (void)handleInterruption:(NSNotification *)note
{
  // AVAudioSession posts on its own thread; the engine graph is owned by
  // the main thread, so hop over before touching it.
  if (!NSThread.isMainThread)
  {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self handleInterruption:note];
    });
    return;
  }

  NSDictionary *info = note.userInfo;
  AVAudioSessionInterruptionType type =
      (AVAudioSessionInterruptionType)[info[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];

  if (type == AVAudioSessionInterruptionTypeBegan)
  {
    // OS deactivated the session for us. Stop the engine; leave AU +
    // render resources allocated so a quick resume doesn't have to
    // rebuild. Per Apple TN2629 we do not call setActive:NO ourselves.
    NSLog(@"[ios-host] interruption began — stopping engine");
    if (self.audioEngine.isRunning) [self.audioEngine stop];
    return;
  }

  if (type == AVAudioSessionInterruptionTypeEnded)
  {
    AVAudioSessionInterruptionOptions opts = (AVAudioSessionInterruptionOptions)
        [info[AVAudioSessionInterruptionOptionKey] unsignedIntegerValue];
    BOOL shouldResume = (opts & AVAudioSessionInterruptionOptionShouldResume) != 0;
    NSLog(@"[ios-host] interruption ended — shouldResume=%d", (int)shouldResume);
    if (!shouldResume) return;

    NSError *err = nil;
    [[AVAudioSession sharedInstance] setActive:YES error:&err];
    if (err)
    {
      NSLog(@"[ios-host] setActive after interruption: %@", err);
      return;
    }

    // Rate may have changed during interruption (different route picked
    // up by the system). Rebuild graph if so; otherwise restart engine.
    // A zero-output AU (MIDI effect) has no bus to compare — skip the check.
    double currentRate = [AVAudioSession sharedInstance].sampleRate;
    AVAudioFormat *currentFmt =
        self.audioUnit.outputBusses.count > 0 ? self.audioUnit.outputBusses[0].format : nil;
    if (currentFmt && fabs(currentRate - currentFmt.sampleRate) > 1.0)
    {
      NSLog(@"[ios-host] sample rate changed %g -> %g; rebuilding graph", currentFmt.sampleRate,
            currentRate);
      [self tearDownEngineGraph];
      [self buildEngineGraph];
      return;
    }

    if (![self.audioEngine startAndReturnError:&err])
      NSLog(@"[ios-host] AVAudioEngine restart: %@", err);
  }
}

- (void)handleRouteChange:(NSNotification *)note
{
  // AVAudioSession posts on its own thread; the engine graph is owned by
  // the main thread, so hop over before touching it.
  if (!NSThread.isMainThread)
  {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self handleRouteChange:note];
    });
    return;
  }

  NSDictionary *info = note.userInfo;
  AVAudioSessionRouteChangeReason reason =
      (AVAudioSessionRouteChangeReason)[info[AVAudioSessionRouteChangeReasonKey] unsignedIntegerValue];

  AVAudioSession *session = [AVAudioSession sharedInstance];
  NSLog(@"[ios-host] route change: reason=%lu rate=%.0f buffer=%.3fms", (unsigned long)reason,
        session.sampleRate, session.IOBufferDuration * 1000.0);

  // Hardware rate change (AirPlay handoff, USB-C audio swap, etc.) — the
  // AU output bus format no longer matches reality. Rebuild graph.
  // A zero-output AU (MIDI effect) has no bus to compare — skip the check.
  AVAudioFormat *currentFmt =
      self.audioUnit.outputBusses.count > 0 ? self.audioUnit.outputBusses[0].format : nil;
  if (currentFmt && fabs(session.sampleRate - currentFmt.sampleRate) > 1.0)
  {
    NSLog(@"[ios-host] route change sample rate %g -> %g; rebuilding graph", currentFmt.sampleRate,
          session.sampleRate);
    [self tearDownEngineGraph];
    [self buildEngineGraph];
    return;
  }

  // Route change without rate change (headphones unplug to speaker, etc.)
  // — engine usually keeps running, but on some routes iOS quietly stops
  // it. Restart if needed.
  if (!self.audioEngine.isRunning)
  {
    NSError *err = nil;
    if (![self.audioEngine startAndReturnError:&err])
      NSLog(@"[ios-host] AVAudioEngine restart after route change: %@", err);
  }
}

- (void)handleAppDidBecomeActive:(NSNotification *)note
{
  // Belt-and-suspenders: any silent failure that left the engine stopped
  // (a notification we missed, an OS-side route change without callback)
  // gets a recovery chance here.
  if (!self.audioEngine || self.audioEngine.isRunning) return;
  NSError *err = nil;
  if (![self.audioEngine startAndReturnError:&err])
    NSLog(@"[ios-host] AVAudioEngine restart on becomeActive: %@", err);
}

- (void)handleAppWillTerminate:(NSNotification *)note
{
  NSLog(@"[ios-host] app terminating — clean shutdown");
  [self tearDownEngineGraph];
  NSError *err = nil;
  [[AVAudioSession sharedInstance] setActive:NO
                                 withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                       error:&err];
  if (err) NSLog(@"[ios-host] setActive:NO on terminate: %@", err);
}

- (void)embedPluginVC:(UIViewController *)vc
{
  [self addChildViewController:vc];
  vc.view.translatesAutoresizingMaskIntoConstraints = NO;
  [self.view addSubview:vc.view];
  [NSLayoutConstraint activateConstraints:@[
    [vc.view.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
    [vc.view.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor],
    [vc.view.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
    [vc.view.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],
  ]];
  [vc didMoveToParentViewController:self];
  self.statusLabel.hidden = YES;
}

@end

@implementation IOSHostAppDelegate

- (BOOL)application:(UIApplication *)application
    didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
  self.window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
  self.window.rootViewController = [[IOSHostViewController alloc] init];
  [self.window makeKeyAndVisible];
  return YES;
}

@end
