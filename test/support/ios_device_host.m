// The app around a test/ios engine test when it runs on a real iPhone or iPad
// (ios_engine_test --device, see test/support/ios_device.sh).
//
// iOS kills a process launched as an app that does not finish launching
// within about 20 s (the launch watchdog), so a bare command-line test cannot
// run there. This host is linked with the test and set as the entry point
// (-e _soloud_ios_device_host_main): it runs UIApplicationMain with one plain
// window scene and, once the scene is active, calls the test's own main() on
// a thread of its own. The test's main() starts its worker and returns (its
// CFRunLoopRun() has nothing to run on that thread); the main thread keeps
// serving the main queue through UIKit, as the test expects, and the worker
// ends the process with exit().
//
// Plain Objective-C (not C++), where calling main() is allowed.

#import <UIKit/UIKit.h>

extern int main(int argc, char **argv);

static int gArgc;
static char **gArgv;

@interface SoloudTestSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) UIWindow *window;
@end

@implementation SoloudTestSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions {
    UIWindow *window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    window.rootViewController = [[UIViewController alloc] init];
    window.rootViewController.view.backgroundColor = [UIColor systemBackgroundColor];
    [window makeKeyAndVisible];
    self.window = window;
}

- (void)sceneDidBecomeActive:(UIScene *)scene {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        [NSThread detachNewThreadWithBlock:^{
            main(gArgc, gArgv);
        }];
    });
}
@end

@interface SoloudTestAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation SoloudTestAppDelegate
- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                                   options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *config = [[UISceneConfiguration alloc] initWithName:@"Default"
                                                                  sessionRole:connectingSceneSession.role];
    config.delegateClass = [SoloudTestSceneDelegate class];
    return config;
}
@end

int soloud_ios_device_host_main(int argc, char **argv) {
    gArgc = argc;
    gArgv = argv;
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([SoloudTestAppDelegate class]));
    }
}
