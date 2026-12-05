#import "AppDelegate.h"
#import <stdlib.h>
#import "BenchViewController.h"
#import "Pelican2DViewController.h"
#import "Pelican3DViewController.h"
#import "Carousel3DViewController.h"

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
    setprogname("UnityPosterExtension");
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;

    UITabBarController *tabs = [[UITabBarController alloc] init];
    BenchViewController *bench = [[BenchViewController alloc] init];
    Pelican2DViewController *pelican2d = [[Pelican2DViewController alloc] init];
    Pelican3DViewController *pelican3d = [[Pelican3DViewController alloc] init];
    Carousel3DViewController *carousel = [[Carousel3DViewController alloc] init];
    bench.title = @"基准测试";
    pelican2d.title = @"2D 鹈鹕";
    pelican3d.title = @"3D 鹈鹕";
    carousel.title = @"3D 旋转木马";
    bench.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"基准" image:[UIImage systemImageNamed:@"speedometer"] tag:0];
    pelican2d.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"2D" image:[UIImage systemImageNamed:@"bicycle"] tag:1];
    pelican3d.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"3D" image:[UIImage systemImageNamed:@"cube"] tag:2];
    carousel.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"木马" image:[UIImage systemImageNamed:@"circle.grid.3x3.fill"] tag:3];
    tabs.viewControllers = @[bench, pelican2d, pelican3d, carousel];
    tabs.tabBar.itemPositioning = UITabBarItemPositioningFill;
    tabs.tabBar.tintColor = [UIColor colorWithRed:0.45 green:0.95 blue:0.55 alpha:1.0];
    tabs.tabBar.unselectedItemTintColor = [UIColor colorWithWhite:0.55 alpha:1.0];

    self.window.rootViewController = tabs;
    [self.window makeKeyAndVisible];
    return YES;
}

@end
