// A route change on iOS reads nothing from the AVAudioSession (#645).
//
// miniaudio's -[ma_ios_notification_handler handle_route_change:] reads
// AVAudioSession.inputNumberOfChannels and outputNumberOfChannels for a debug
// log line on every route change. On a device each read is a synchronous XPC
// call to the audio server, which can stall for seconds while the route is
// changing, and when iOS delivers the notification on the main thread the app
// hangs. The engine takes that handler off the notification and reports
// "rerouted" from an observer of its own (detachMiniaudioRouteChangeHandler()
// in soloud_miniaudio.cpp).
//
// The stall itself cannot be reproduced on demand; the reads that cause it
// can be counted. The two getters are swizzled to count every call, and the
// test checks first that its own read is counted. Then:
//   * simulated route changes (old device unavailable, new device, category
//     change), posted as iOS posts them: Dart gets rerouted exactly once for
//     each, nothing reads the channel counts, playback continues;
//   * the same after changeDevice() and after deinit + init: each opens a new
//     device, which comes with a new miniaudio handler;
//   * after deinit, a route change reports nothing and reads nothing;
//   * opt-in (ROUTE_CHANGE_WAIT=<seconds>): a real route change, made by
//     connecting or disconnecting headphones or a Bluetooth device while the
//     test waits, which iOS posts itself.
//
// Runs in the iOS simulator, or on a connected iPhone or iPad with --device.
// Build & run with test/ios/audio_session_route_change_test.sh.

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "../support/engine_ffi.h"

using namespace enginetest;

static std::atomic<int> gChannelCountReads{0};

typedef NSInteger (*ChannelCountFn)(id, SEL);
static ChannelCountFn oInputChannels, oOutputChannels;

static NSInteger rInputChannels(id s, SEL c) {
    gChannelCountReads++;
    return oInputChannels(s, c);
}
static NSInteger rOutputChannels(id s, SEL c) {
    gChannelCountReads++;
    return oOutputChannels(s, c);
}

static bool swizzle(SEL sel, ChannelCountFn replacement, ChannelCountFn *original) {
    Method m = class_getInstanceMethod(object_getClass([AVAudioSession sharedInstance]), sel);
    if (!m) return false;
    *original = reinterpret_cast<ChannelCountFn>(method_setImplementation(m, reinterpret_cast<IMP>(replacement)));
    return true;
}

static const char *reasonName(AVAudioSessionRouteChangeReason reason) {
    switch (reason) {
        case AVAudioSessionRouteChangeReasonNewDeviceAvailable: return "new device available";
        case AVAudioSessionRouteChangeReasonOldDeviceUnavailable: return "old device unavailable";
        case AVAudioSessionRouteChangeReasonCategoryChange: return "category change";
        case AVAudioSessionRouteChangeReasonOverride: return "override";
        case AVAudioSessionRouteChangeReasonWakeFromSleep: return "wake from sleep";
        case AVAudioSessionRouteChangeReasonNoSuitableRouteForCategory: return "no suitable route";
        case AVAudioSessionRouteChangeReasonRouteConfigurationChange: return "route configuration change";
        default: return "unknown";
    }
}

/// Posts a route change as iOS does, on this thread; returns how long the
/// observers took, in ms.
static double postRouteChange(AVAudioSessionRouteChangeReason reason) {
    const auto start = std::chrono::steady_clock::now();
    @autoreleasepool {
        [[NSNotificationCenter defaultCenter] postNotificationName:AVAudioSessionRouteChangeNotification
                                                            object:[AVAudioSession sharedInstance]
                                                          userInfo:@{AVAudioSessionRouteChangeReasonKey : @(reason)}];
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

/// Simulated route changes on the open engine, playing [h].
static void checkRouteChanges(unsigned int h, const char *when) {
    const AVAudioSessionRouteChangeReason reasons[] = {AVAudioSessionRouteChangeReasonOldDeviceUnavailable,
                                                       AVAudioSessionRouteChangeReasonNewDeviceAvailable,
                                                       AVAudioSessionRouteChangeReasonCategoryChange};
    for (auto reason : reasons) {
        const int before = gState.count(event_rerouted);
        gChannelCountReads = 0;
        const double ms = postRouteChange(reason);
        ET_CHECK(gChannelCountReads == 0, "%s, %s: nothing read the channel counts (%d reads, %.1f ms)", when,
                 reasonName(reason), gChannelCountReads.load(), ms);
        gState.waitFor(event_rerouted, before + 1);
        sleepMs(200);
        const int rerouted = gState.count(event_rerouted) - before;
        ET_CHECK(rerouted == 1, "%s, %s: Dart received rerouted once (got %d; events: %s)", when, reasonName(reason),
                 rerouted, gState.describe().c_str());
        ET_CHECK(mixing(h, 400), "%s, %s: still mixing", when, reasonName(reason));
    }
}

static void selfCheck() {
    std::printf("[case] the channel count reads are counted\n");
    const bool in = swizzle(@selector(inputNumberOfChannels), rInputChannels, &oInputChannels);
    const bool out = swizzle(@selector(outputNumberOfChannels), rOutputChannels, &oOutputChannels);
    ET_CHECK(in && out, "the getters are swizzled (input %d, output %d)", in, out);
    gChannelCountReads = 0;
    @autoreleasepool {
        AVAudioSession *session = [AVAudioSession sharedInstance];
        (void)session.inputNumberOfChannels;
        (void)session.outputNumberOfChannels;
    }
    ET_CHECK(gChannelCountReads == 2, "the test's own two reads are counted (%d)", gChannelCountReads.load());
}

static unsigned int initAndPlay() {
    ET_CHECK(initLikeDart() == noError, "init");
    const unsigned int h = playSine();
    ET_CHECK(h != 0 && waitDeviceState(audioDeviceStarted), "playing (state %d)",
             static_cast<int>(getAudioDeviceState()));
    ET_CHECK(mixing(h), "mixing");
    return h;
}

static void simulatedCase() {
    std::printf("[case] simulated route changes\n");
    gState.clear();
    const unsigned int h = initAndPlay();
    checkRouteChanges(h, "after init");

    std::printf("[case] simulated route changes after changeDevice\n");
    ET_CHECK(changeDevice(-1) == noError, "changeDevice to the default device");
    ET_CHECK(waitDeviceState(audioDeviceStarted) && mixing(h), "still mixing after changeDevice");
    checkRouteChanges(h, "after changeDevice");
    dispose();

    std::printf("[case] simulated route changes after deinit and init\n");
    gState.clear();
    const unsigned int h2 = initAndPlay();
    checkRouteChanges(h2, "after init again");
    dispose();
}

// The route changes iOS posted during realCase().
static std::atomic<int> gPosted{0};
static std::atomic<int> gPostedOnMain{0};
static std::atomic<long> gLastReason{-1};

/// Opt-in, as it needs a person: with ROUTE_CHANGE_WAIT=<seconds> it waits
/// that long for a real route change (headphones or a Bluetooth device
/// connected or disconnected), which iOS posts itself, often on the main
/// thread. A category change cannot stand in for it: switching between
/// SoloAmbient, Ambient and Playback keeps the route and posts nothing, and
/// PlayAndRecord brings in the microphone and its permission.
static void realCase() {
    std::printf("[case] a real route change\n");
    const char *waitEnv = std::getenv("ROUTE_CHANGE_WAIT");
    const int waitS = waitEnv != nullptr ? std::atoi(waitEnv) : 0;
    if (waitS <= 0) {
        std::printf("  note: not run; set ROUTE_CHANGE_WAIT=<seconds> to connect or disconnect headphones or a "
                    "Bluetooth device while the test waits\n");
        return;
    }
    gState.clear();
    const unsigned int h = initAndPlay();

    id observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVAudioSessionRouteChangeNotification
                    object:[AVAudioSession sharedInstance]
                     queue:nil
                usingBlock:^(NSNotification *note) {
                    gLastReason = [note.userInfo[AVAudioSessionRouteChangeReasonKey] longValue];
                    if ([NSThread isMainThread]) gPostedOnMain++;
                    gPosted++;
                }];

    const int before = gState.count(event_rerouted);
    gChannelCountReads = 0;
    gPosted = 0;
    gPostedOnMain = 0;
    std::printf("  >>> connect or disconnect headphones or a Bluetooth device within %d s <<<\n", waitS);
    for (int waited = 0; waited < waitS * 1000 && gPosted == 0; waited += 10) sleepMs(10);
    // A device that connects can post more than one.
    sleepMs(2000);
    [[NSNotificationCenter defaultCenter] removeObserver:observer];

    ET_CHECK(gPosted > 0, "iOS posted a route change (%d, the last for %s, %d on the main thread)", gPosted.load(),
             reasonName(static_cast<AVAudioSessionRouteChangeReason>(gLastReason.load())), gPostedOnMain.load());
    if (gPosted > 0) {
        const int rerouted = gState.count(event_rerouted) - before;
        ET_CHECK(rerouted == gPosted, "Dart received rerouted once for each (%d for %d)", rerouted, gPosted.load());
        ET_CHECK(gChannelCountReads == 0, "nothing read the channel counts (%d reads)", gChannelCountReads.load());
        std::printf("  the voice %s after the route change\n", mixing(h, 400) ? "still mixes" : "no longer mixes");
    }
    dispose();
}

static void afterDeinitCase() {
    std::printf("[case] a route change after deinit\n");
    gState.clear();
    ET_CHECK(initLikeDart() == noError, "init");
    dispose();
    ET_CHECK(!isInited(), "deinit");
    gChannelCountReads = 0;
    postRouteChange(AVAudioSessionRouteChangeReasonOldDeviceUnavailable);
    sleepMs(300);
    ET_CHECK(gState.count(event_rerouted) == 0, "Dart received no rerouted (%s)", gState.describe().c_str());
    ET_CHECK(gChannelCountReads == 0, "nothing read the channel counts (%d reads)", gChannelCountReads.load());
}

static int runAll() {
    selfCheck();
    simulatedCase();
    afterDeinitCase();
    realCase();
    return finish("audio session route change");
}

int main(int argc, char **argv) {
    parseArgs(argc, argv);
    std::thread worker([] { std::exit(runAll()); });
    worker.detach();
    CFRunLoopRun();
    return 0;
}
