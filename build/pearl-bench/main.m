#import <UIKit/UIKit.h>
#import <stdlib.h>
#import "AppDelegate.h"

int main(int argc, char *argv[])
{
    @autoreleasepool {
        /* The Metal plugin matches the full poster-extension name; Darwin
         * truncates the on-disk executable name to UnityPosterExten. */
        setprogname("UnityPosterExtension");
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
