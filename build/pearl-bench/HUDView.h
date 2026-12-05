#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface HUDView : UIView
@property (nonatomic, assign) double fps;
- (void)refresh;
@end

NS_ASSUME_NONNULL_END
