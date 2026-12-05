#import "HUDView.h"
#import "PearlTelemetry.h"

@implementation HUDView {
    UILabel *_label;
}

- (instancetype)initWithFrame:(CGRect)frame
{
    self = [super initWithFrame:frame];
    if (!self) return nil;
    self.backgroundColor = [UIColor colorWithWhite:0.12 alpha:0.86];
    self.layer.cornerRadius = 10;
    self.layer.masksToBounds = YES;
    self.userInteractionEnabled = NO;
    _label = [[UILabel alloc] initWithFrame:CGRectZero];
    _label.translatesAutoresizingMaskIntoConstraints = NO;
    _label.numberOfLines = 2;
    _label.font = [UIFont monospacedSystemFontOfSize:10 weight:UIFontWeightMedium];
    _label.textColor = [UIColor colorWithRed:0.60 green:1.0 blue:0.68 alpha:1.0];
    _label.backgroundColor = [UIColor clearColor];
    [self addSubview:_label];
    [NSLayoutConstraint activateConstraints:@[
        [_label.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:10],
        [_label.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-10],
        [_label.topAnchor constraintEqualToAnchor:self.topAnchor constant:5],
        [_label.bottomAnchor constraintEqualToAnchor:self.bottomAnchor constant:-5],
    ]];
    [self refresh];
    return self;
}

- (void)setFps:(double)fps
{
    _fps = fps;
    [self refresh];
}

- (void)refresh
{
    PearlTelemetry *telemetry = PearlTelemetry.shared;
    [telemetry refresh];
    NSString *fpsText = _fps > 0.05 ? [NSString stringWithFormat:@"FPS %.1f", _fps] : @"FPS --";

    NSString *load = telemetry.cpuLoadText;
    NSRange perCore = [load rangeOfString:@"  ["];
    if (perCore.location != NSNotFound) load = [load substringToIndex:perCore.location];

    NSString *memory = telemetry.memoryText;
    memory = [memory stringByReplacingOccurrencesOfString:@"内存: " withString:@"内存 "];
    memory = [memory stringByReplacingOccurrencesOfString:@" GB" withString:@"G"];

    NSString *cpu = telemetry.cpuFrequencyText;
    cpu = [cpu stringByReplacingOccurrencesOfString:@"CPU 频率: " withString:@"CPU "];

    NSString *gpu = telemetry.gpuDeviceText;
    NSString *gpuFreq = telemetry.gpuFrequencyText;
    if ([gpuFreq containsString:@"未暴露"]) gpuFreq = @"频率未暴露";
    else gpuFreq = [gpuFreq stringByReplacingOccurrencesOfString:@"GPU 频率: " withString:@""];

    NSString *text = [NSString stringWithFormat:@"%@   %@   %@\n%@   %@ %@",
                      fpsText, load, memory, cpu, gpu, gpuFreq];
    if ([_label.text isEqualToString:text]) return;
    _label.text = text;
}

@end
