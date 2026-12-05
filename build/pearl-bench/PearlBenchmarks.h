#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef void (^PearlBenchLogBlock)(NSString *line);

@interface PearlBenchmarks : NSObject
+ (void)runAllWithLog:(PearlBenchLogBlock)log;
@end

NS_ASSUME_NONNULL_END
