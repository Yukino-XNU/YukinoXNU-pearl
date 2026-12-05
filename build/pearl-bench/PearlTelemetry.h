#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface PearlTelemetry : NSObject
@property (class, readonly) PearlTelemetry *shared;

- (void)refresh;

@property (nonatomic, readonly) NSString *cpuFrequencyText;
@property (nonatomic, readonly) NSString *gpuFrequencyText;
@property (nonatomic, readonly) NSString *cpuLoadText;
@property (nonatomic, readonly) NSString *memoryText;
@property (nonatomic, readonly) NSString *socText;
@property (nonatomic, readonly) NSString *gpuDeviceText;
@property (nonatomic, readonly) double cpuLoadPercent;
@property (nonatomic, readonly) NSString *iokitDump;
@end

NS_ASSUME_NONNULL_END
