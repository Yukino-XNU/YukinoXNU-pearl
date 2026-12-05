#import "PearlTelemetry.h"

#import <mach/mach.h>
#import <mach/host_info.h>
#import <sys/sysctl.h>
#import <sys/param.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

static NSString *SysctlString(const char *name)
{
    size_t size = 0;
    if (sysctlbyname(name, NULL, &size, NULL, 0) != 0 || size == 0 || size > 4096) return nil;
    char *buffer = calloc(1, size + 1);
    if (!buffer) return nil;
    NSString *result = nil;
    if (sysctlbyname(name, buffer, &size, NULL, 0) == 0) result = [NSString stringWithUTF8String:buffer];
    free(buffer);
    return result;
}

static BOOL SysctlU64(const char *name, uint64_t *out)
{
    uint64_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, NULL, 0) != 0) return NO;
    if (size == 4) {
        uint32_t small = 0;
        memcpy(&small, &value, sizeof(small));
        value = small;
    } else if (size != 8) {
        return NO;
    }
    if (out) *out = value;
    return YES;
}

static NSString *FormatHz(uint64_t hz)
{
    if (hz >= 1000000000ULL) return [NSString stringWithFormat:@"%.2f GHz", hz / 1e9];
    if (hz >= 1000000ULL) return [NSString stringWithFormat:@"%.0f MHz", hz / 1e6];
    if (hz >= 1000ULL) return [NSString stringWithFormat:@"%.0f kHz", hz / 1e3];
    return [NSString stringWithFormat:@"%llu Hz", (unsigned long long)hz];
}

static NSString *FormatMaybeHz(uint64_t value)
{
    if (value >= 1000000ULL) return FormatHz(value);
    if (value >= 1000ULL) return [NSString stringWithFormat:@"%.0f MHz", value / 1000.0];
    return [NSString stringWithFormat:@"%llu", (unsigned long long)value];
}

static uint64_t ProcessorTicks(const processor_cpu_load_info_t load)
{
    uint64_t busy = 0;
    for (int i = 0; i < CPU_STATE_MAX; i++) {
        if (i != CPU_STATE_IDLE) busy += load->cpu_ticks[i];
    }
    return busy;
}

static uint64_t ProcessorTotal(const processor_cpu_load_info_t load)
{
    uint64_t total = 0;
    for (int i = 0; i < CPU_STATE_MAX; i++) total += load->cpu_ticks[i];
    return total;
}

@interface PearlTelemetry ()
@property (nonatomic, readwrite) NSString *cpuFrequencyText;
@property (nonatomic, readwrite) NSString *gpuFrequencyText;
@property (nonatomic, readwrite) NSString *cpuLoadText;
@property (nonatomic, readwrite) NSString *memoryText;
@property (nonatomic, readwrite) NSString *socText;
@property (nonatomic, readwrite) NSString *gpuDeviceText;
@property (nonatomic, readwrite) double cpuLoadPercent;
@property (nonatomic, readwrite) NSString *iokitDump;
@end

@implementation PearlTelemetry {
    id<MTLDevice> _metalDevice;
    BOOL _metalProbed;
    NSString *_gpuName;
    NSString *_gpuProps;
    uint64_t _cpuMaxHz;
    uint64_t _cpuMinHz;
    uint64_t _cpuNominalHz;
    natural_t _prevCPUCount;
    processor_cpu_load_info_t _prevLoad;
    mach_msg_type_number_t _prevLoadCount;
    NSMutableString *_dump;
}

+ (PearlTelemetry *)shared
{
    static PearlTelemetry *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ shared = [[PearlTelemetry alloc] init]; });
    return shared;
}

- (instancetype)init
{
    self = [super init];
    if (!self) return nil;
    _cpuFrequencyText = @"CPU 频率: 未暴露";
    _gpuFrequencyText = @"GPU 频率: 未暴露";
    _cpuLoadText = @"CPU 负载: --";
    _memoryText = @"内存: --";
    _socText = @"SoC: --";
    _gpuDeviceText = @"GPU: --";
    _iokitDump = @"";
    _dump = [NSMutableString string];
    [self probeStatic];
    return self;
}

- (void)probeStatic
{
    uint64_t hz = 0;
    if (SysctlU64("hw.cpufrequency", &hz)) _cpuNominalHz = hz;
    if (SysctlU64("hw.cpufrequency_max", &hz)) _cpuMaxHz = hz;
    if (SysctlU64("hw.cpufrequency_min", &hz)) _cpuMinHz = hz;

    NSString *brand = SysctlString("machdep.cpu.brand_string");
    NSString *machine = SysctlString("hw.machine");
    NSString *model = SysctlString("hw.model");
    uint64_t ncpu = 0, phys = 0;
    SysctlU64("hw.ncpu", &ncpu);
    SysctlU64("hw.physicalcpu", &phys);
    NSMutableString *soc = [NSMutableString string];
    if (brand.length) [soc appendString:brand];
    else if (machine.length) [soc appendString:machine];
    if (model.length) [soc appendFormat:@" (%@)", model];
    if (ncpu) [soc appendFormat:@"  %llu 核", (unsigned long long)ncpu];
    if (phys && phys != ncpu) [soc appendFormat:@" / %llu 物理", (unsigned long long)phys];
    _socText = soc.length ? [@"SoC: " stringByAppendingString:soc] : @"SoC: 未知";

    [self probeGPU];
    [self refresh];
}

- (void)probeGPU
{
    _metalProbed = YES;
    _metalDevice = MTLCreateSystemDefaultDevice();
    if (_metalDevice) {
        _gpuName = _metalDevice.name ?: @"Metal 设备";
        _gpuDeviceText = [NSString stringWithFormat:@"GPU: %@", _gpuName];
    } else {
        _gpuName = nil;
        _gpuDeviceText = @"GPU: Metal 不可用";
    }

    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSArray<NSString *> *classes = @[@"MaliService", @"IOAcceleratorES", @"IOGPU"];
    for (NSString *className in classes) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(className.UTF8String));
        if (!service) continue;
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(service, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            NSDictionary *dict = (__bridge_transfer NSDictionary *)props;
            [lines addObject:[NSString stringWithFormat:@"[%@] %@", className, dict.description]];
        }
        IOObjectRelease(service);
    }
    _gpuProps = lines.count ? [lines componentsJoinedByString:@"\n"] : @"(无 IOKit 属性)";

    NSMutableString *freq = [NSMutableString string];
    for (NSString *key in @[@"hw.gpufrequency", @"hw.gpu.frequency", @"hw.mali.frequency",
                            @"hw.gpu.curfreq", @"hw.gpu.maxfreq", @"hw.gpu.minfreq",
                            @"hw.gpu.freq", @"hw.mali.freq"]) {
        uint64_t value = 0;
        if (SysctlU64(key.UTF8String, &value) && value) {
            [freq appendFormat:@"%@=%@  ", key, FormatMaybeHz(value)];
        }
    }
    // Pull frequency-looking numbers out of the IOKit text.
    NSString *lower = _gpuProps.lowercaseString;
    for (NSString *needle in @[@"freq", @"clock", @"mhz"]) {
        NSRange range = [lower rangeOfString:needle];
        if (range.location != NSNotFound) {
            NSUInteger start = range.location > 40 ? range.location - 40 : 0;
            NSUInteger len = MIN((NSUInteger)120, _gpuProps.length - start);
            [freq appendFormat:@"[%@@%lu] %@  ", needle, (unsigned long)start,
                                [_gpuProps substringWithRange:NSMakeRange(start, len)]];
            break;
        }
    }
    if (freq.length) _gpuFrequencyText = [@"GPU 频率: " stringByAppendingString:freq];
    else if (_metalDevice) _gpuFrequencyText = [NSString stringWithFormat:@"GPU 频率: 内核未暴露 (%@)", _gpuName];
    else _gpuFrequencyText = @"GPU 频率: 未暴露";

    NSMutableString *dump = [NSMutableString string];
    [dump appendFormat:@"progname=%s pid=%d\n", getprogname(), getpid()];
    [dump appendFormat:@"Metal: %@\n", _metalDevice ? _metalDevice.description : @"nil"];
    if (_metalDevice) {
        [dump appendFormat:@"name=%@ unified=%d maxBuffer=%llu\n",
            _metalDevice.name, (int)_metalDevice.hasUnifiedMemory,
            (unsigned long long)_metalDevice.maxBufferLength];
    }
    [dump appendFormat:@"sysctl hw.cpufrequency=%llu max=%llu min=%llu\n",
        (unsigned long long)_cpuNominalHz, (unsigned long long)_cpuMaxHz, (unsigned long long)_cpuMinHz];
    NSMutableString *gp = [NSMutableString stringWithString:_gpuProps ?: @""];
    [gp appendString:@"\n--- sandbox probe ---\n"];
    const char *bundle = "/System/Library/Extensions/PearlMetal.bundle";
    errno = 0;
    int bundleAccess = access(bundle, R_OK);
    [gp appendFormat:@"plugin bundle access=%d errno=%d\n", bundleAccess, errno];
    char executable[PATH_MAX];
    snprintf(executable, sizeof(executable), "%s/PearlMetal", bundle);
    errno = 0;
    int executableAccess = access(executable, R_OK);
    [gp appendFormat:@"plugin exe access=%d errno=%d\n", executableAccess, errno];
    for (NSString *serviceName in @[@"IOAcceleratorES", @"MaliService"]) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(serviceName.UTF8String));
        if (!service) { [gp appendFormat:@"%@ service=missing\n", serviceName]; continue; }
        io_connect_t connection = 0;
        kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
        [gp appendFormat:@"%@ open=0x%x\n", serviceName, kr];
        if (kr == KERN_SUCCESS) IOServiceClose(connection);
        IOObjectRelease(service);
    }
    [gp appendFormat:@"MTLCreateSystemDefaultDevice=%@\n", _metalDevice ? @"device" : @"nil"];
    _gpuProps = gp;
    [dump appendFormat:@"IOKit:\n%@\n", _gpuProps];
    _iokitDump = dump;
    [[_iokitDump dataUsingEncoding:NSUTF8StringEncoding] writeToFile:@"/var/tmp/PearlBenchGPU.log" atomically:YES];
}

- (void)refresh
{
    // CPU frequency: nominal and max are usually all XNU exposes on this port.
    uint64_t nowHz = 0;
    if (SysctlU64("hw.cpufrequency", &nowHz) && nowHz) _cpuNominalHz = nowHz;
    if (_cpuNominalHz || _cpuMaxHz || _cpuMinHz) {
        NSMutableString *text = [NSMutableString string];
        if (_cpuNominalHz) [text appendFormat:@"%@", FormatHz(_cpuNominalHz)];
        else if (_cpuMaxHz) [text appendFormat:@"≤%@", FormatHz(_cpuMaxHz)];
        if (_cpuMinHz && _cpuMaxHz && _cpuMaxHz != _cpuMinHz)
            [text appendFormat:@" (%@–%@)", FormatHz(_cpuMinHz), FormatHz(_cpuMaxHz)];
        _cpuFrequencyText = [@"CPU 频率: " stringByAppendingString:text];
    } else {
        _cpuFrequencyText = @"CPU 频率: 内核未暴露";
    }

    [self refreshCPULoad];
    [self refreshMemory];
}

- (void)refreshCPULoad
{
    natural_t count = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t infoCount = 0;
    kern_return_t kr = host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO,
                                           &count, &info, &infoCount);
    if (kr != KERN_SUCCESS || !info || !count) {
        _cpuLoadText = @"CPU 负载: --";
        _cpuLoadPercent = 0;
        return;
    }
    processor_cpu_load_info_t loads = (processor_cpu_load_info_t)info;
    uint64_t busyDelta = 0, totalDelta = 0;
    NSMutableString *perCore = [NSMutableString string];
    for (natural_t i = 0; i < count; i++) {
        uint64_t busy = ProcessorTicks(&loads[i]);
        uint64_t total = ProcessorTotal(&loads[i]);
        if (i < _prevCPUCount && _prevLoad) {
            uint64_t db = busy - ProcessorTicks(&_prevLoad[i]);
            uint64_t dt = total - ProcessorTotal(&_prevLoad[i]);
            busyDelta += db;
            totalDelta += dt;
            if (dt) {
                if (perCore.length) [perCore appendString:@" "];
                [perCore appendFormat:@"%d%%", (int)(db * 100 / dt)];
            }
        }
    }
    if (_prevLoad) {
        vm_deallocate(mach_task_self(), (vm_address_t)_prevLoad,
                      _prevLoadCount * sizeof(integer_t));
    }
    _prevCPUCount = count;
    _prevLoad = loads;
    _prevLoadCount = infoCount;
    // The array is kept for the next delta; it is freed above on the next call.

    if (totalDelta) {
        _cpuLoadPercent = 100.0 * (double)busyDelta / (double)totalDelta;
        _cpuLoadText = [NSString stringWithFormat:@"CPU 负载: %.0f%%  [%@]", _cpuLoadPercent, perCore];
    } else {
        _cpuLoadPercent = 0;
        _cpuLoadText = @"CPU 负载: 采样中…";
    }
}

- (void)refreshMemory
{
    uint64_t total = 0;
    SysctlU64("hw.memsize", &total);
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_statistics64_data_t stats;
    memset(&stats, 0, sizeof(stats));
    kern_return_t kr = host_statistics64(mach_host_self(), HOST_VM_INFO64,
                                         (host_info64_t)&stats, &count);
    if (kr != KERN_SUCCESS || !total) {
        _memoryText = @"内存: --";
        return;
    }
    uint64_t page = vm_page_size ? vm_page_size : 16384;
    uint64_t used = (uint64_t)(stats.active_count + stats.wire_count + stats.compressor_page_count) * page;
    _memoryText = [NSString stringWithFormat:@"内存: %.1f / %.1f GB",
                   used / 1073741824.0, total / 1073741824.0];
}

@end
