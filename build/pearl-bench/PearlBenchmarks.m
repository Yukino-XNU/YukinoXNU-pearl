#import "PearlBenchmarks.h"
#import "PearlTelemetry.h"

#import <mach/mach.h>
#import <mach/mach_time.h>
#import <sys/sysctl.h>
#import <sys/stat.h>
#import <fcntl.h>
#import <unistd.h>
#import <pthread.h>
#import <arm_neon.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <math.h>

typedef void (^PearlBenchLogBlock)(NSString *line);

static double NowSeconds(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (double)t * (double)tb.numer / (double)tb.denom / 1e9;
}

static NSString *FormatMBs(double bytes, double seconds)
{
    if (seconds <= 0) return @"--";
    return [NSString stringWithFormat:@"%.1f MB/s", bytes / seconds / 1e6];
}

static NSString *FormatGBs(double bytes, double seconds)
{
    if (seconds <= 0) return @"--";
    return [NSString stringWithFormat:@"%.2f GB/s", bytes / seconds / 1e9];
}

static NSString *FormatIOPS(double ops, double seconds)
{
    if (seconds <= 0) return @"--";
    return [NSString stringWithFormat:@"%.0f IOPS", ops / seconds];
}

static uint64_t SysctlU64Value(const char *name)
{
    uint64_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, NULL, 0) != 0) return 0;
    if (size == 4) {
        uint32_t small = 0;
        memcpy(&small, &value, sizeof(small));
        return small;
    }
    return size == 8 ? value : 0;
}

static void PearlEmit(PearlBenchLogBlock emit, NSString *format, ...)
{
    if (!emit) return;
    va_list args;
    va_start(args, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:args];
    va_end(args);
    emit(line);
}

#pragma mark - CPU

typedef struct {
    double seconds;
    uint64_t iterations;
    uint64_t checksum;
} PearlFPWorker;

static void *PearlFPWorkerMain(void *argument)
{
    PearlFPWorker *worker = (PearlFPWorker *)argument;
    enum { N = 4096 };
    float *values = malloc(N * sizeof(float));
    if (!values) return NULL;
    for (int i = 0; i < N; i++) values[i] = 1.0f + (float)i * 1e-6f;
    float32x4_t accumulator = vdupq_n_f32(0.0f);
    uint64_t iterations = 0;
    double deadline = NowSeconds() + worker->seconds;
    while (NowSeconds() < deadline) {
        for (int i = 0; i < N; i += 4) {
            float32x4_t x = vld1q_f32(values + i);
            accumulator = vfmaq_f32(accumulator, x, vdupq_n_f32(1.0000001f));
        }
        vst1q_f32(values, accumulator);
        iterations++;
    }
    float checksum = vaddvq_f32(accumulator);
    worker->iterations = iterations;
    worker->checksum = (uint64_t)(checksum * 1000.0f);
    free(values);
    return NULL;
}

static double PearlRunFP(int threads, double seconds, uint64_t *checksum)
{
    if (threads < 1) threads = 1;
    pthread_t *tids = calloc((size_t)threads, sizeof(pthread_t));
    PearlFPWorker *workers = calloc((size_t)threads, sizeof(PearlFPWorker));
    if (!tids || !workers) { free(tids); free(workers); return 0; }
    double start = NowSeconds();
    for (int i = 0; i < threads; i++) {
        workers[i].seconds = seconds;
        pthread_create(&tids[i], NULL, PearlFPWorkerMain, &workers[i]);
    }
    uint64_t total = 0, sum = 0;
    for (int i = 0; i < threads; i++) {
        pthread_join(tids[i], NULL);
        total += workers[i].iterations;
        sum += workers[i].checksum;
    }
    double elapsed = NowSeconds() - start;
    if (checksum) *checksum = sum;
    // Each iteration performs N/4 vector FMAs = N/4 * 8 FLOPs.
    double flops = (double)total * (4096.0 / 4.0) * 8.0;
    free(tids);
    free(workers);
    return elapsed > 0 ? flops / elapsed / 1e9 : 0;
}

static void PearlRunInteger(int threads, double seconds, double *gops, uint64_t *checksum)
{
    if (threads < 1) threads = 1;
    __block uint64_t total = 0;
    __block uint64_t sum = 0;
    double start = NowSeconds();
    dispatch_apply((size_t)threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t index) {
        (void)index;
        uint64_t x = 0x9e3779b97f4a7c15ULL + index;
        uint64_t count = 0;
        double deadline = NowSeconds() + seconds;
        while (NowSeconds() < deadline) {
            for (int i = 0; i < 4096; i++) {
                x = x * 6364136223846793005ULL + 1442695040888963407ULL;
                x ^= x >> 33;
                x += 0x9e3779b97f4a7c15ULL;
            }
            count += 4096;
        }
        __atomic_fetch_add(&total, count, __ATOMIC_RELAXED);
        __atomic_fetch_add(&sum, x, __ATOMIC_RELAXED);
    });
    double elapsed = NowSeconds() - start;
    if (gops) *gops = elapsed > 0 ? (double)total * 3.0 / elapsed / 1e9 : 0;
    if (checksum) *checksum = sum;
}

#pragma mark - RAM

static double PearlMemsetBandwidth(size_t bytes, int threads)
{
    void *buffer = malloc(bytes);
    if (!buffer) return 0;
    // Warm the mapping: the first write must not charge page faults to the test.
    memset(buffer, 0x5A, bytes);
    double best = 0;
    for (int run = 0; run < 3; run++) {
        double start = NowSeconds();
        if (threads <= 1) {
            memset(buffer, 0xA5, bytes);
        } else {
            size_t chunk = bytes / (size_t)threads;
            dispatch_apply((size_t)threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t index) {
                uint8_t *p = (uint8_t *)buffer + index * chunk;
                size_t n = index + 1 == (size_t)threads ? bytes - index * chunk : chunk;
                memset(p, 0xA5, n);
            });
        }
        double elapsed = NowSeconds() - start;
        double gbs = elapsed > 0 ? (double)bytes / elapsed / 1e9 : 0;
        if (gbs > best) best = gbs;
    }
    free(buffer);
    return best;
}

static double PearlMemcpyBandwidth(size_t bytes, int threads)
{
    void *source = malloc(bytes);
    void *destination = malloc(bytes);
    if (!source || !destination) { free(source); free(destination); return 0; }
    // Warm both mappings and the copy path.
    memset(source, 0x5A, bytes);
    memset(destination, 0xA5, bytes);
    memcpy(destination, source, bytes);
    double best = 0;
    for (int run = 0; run < 3; run++) {
        double start = NowSeconds();
        if (threads <= 1) {
            memcpy(destination, source, bytes);
        } else {
            size_t chunk = bytes / (size_t)threads;
            dispatch_apply((size_t)threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t index) {
                uint8_t *s = (uint8_t *)source + index * chunk;
                uint8_t *d = (uint8_t *)destination + index * chunk;
                size_t n = index + 1 == (size_t)threads ? bytes - index * chunk : chunk;
                memcpy(d, s, n);
            });
        }
        double elapsed = NowSeconds() - start;
        // A copy reads bytes and writes bytes.
        double gbs = elapsed > 0 ? (double)bytes * 2.0 / elapsed / 1e9 : 0;
        if (gbs > best) best = gbs;
    }
    free(source);
    free(destination);
    return best;
}

#pragma mark - UFS

static NSString *PearlBenchDirectory(void)
{
    NSString *dir = NSTemporaryDirectory();
    if (!dir.length) dir = @"/var/tmp";
    dir = [dir stringByAppendingPathComponent:@"PearlBench"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    if (![[NSFileManager defaultManager] isWritableFileAtPath:dir]) {
        dir = @"/var/tmp/PearlBench";
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    }
    return dir;
}

static BOOL PearlWriteFull(int fd, const void *buffer, size_t length, off_t offset)
{
    const uint8_t *p = buffer;
    while (length) {
        ssize_t n = pwrite(fd, p, length, offset);
        if (n <= 0) return NO;
        p += n; length -= (size_t)n; offset += n;
    }
    return YES;
}

static void PearlRunStorage(PearlBenchLogBlock emit)
{
    NSString *directory = PearlBenchDirectory();
    NSString *path = [directory stringByAppendingPathComponent:@"ufs-test.bin"];
    const size_t total = (size_t)128 * 1024 * 1024;
    const size_t block = (size_t)1024 * 1024;
    const size_t randomBlock = 4096;
    const unsigned randomOperations = 8192;
    void *buffer = malloc(block);
    if (!buffer) { PearlEmit(emit, @"UFS: 无法分配缓冲区"); return; }
    arc4random_buf(buffer, block);
    unlink(path.fileSystemRepresentation);

    int fd = open(path.fileSystemRepresentation, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        PearlEmit(emit, @"UFS: 无法创建测试文件 (%s)", strerror(errno));
        free(buffer);
        return;
    }
    fcntl(fd, F_NOCACHE, 1);

    // Sequential write
    double start = NowSeconds();
    BOOL ok = YES;
    for (size_t offset = 0; offset < total; offset += block) {
        if (!PearlWriteFull(fd, buffer, block, (off_t)offset)) { ok = NO; break; }
    }
    fcntl(fd, F_FULLFSYNC);
    double writeSeconds = NowSeconds() - start;
    PearlEmit(emit, @"UFS 顺序写 128 MiB: %@%@", FormatMBs((double)total, writeSeconds), ok ? @"" : @" (失败)");

    // Sequential read
    close(fd);
    fd = open(path.fileSystemRepresentation, O_RDONLY);
    if (fd >= 0) {
        fcntl(fd, F_NOCACHE, 1);
        start = NowSeconds();
        size_t readTotal = 0;
        for (;;) {
            ssize_t n = pread(fd, buffer, block, (off_t)readTotal);
            if (n <= 0) break;
            readTotal += (size_t)n;
        }
        double readSeconds = NowSeconds() - start;
        PearlEmit(emit, @"UFS 顺序读 128 MiB: %@", FormatMBs((double)readTotal, readSeconds));
        close(fd);
    }

    // Random 4K read
    fd = open(path.fileSystemRepresentation, O_RDONLY);
    if (fd >= 0) {
        fcntl(fd, F_NOCACHE, 1);
        void *small = malloc(randomBlock);
        uint64_t seed = 0x12345678;
        start = NowSeconds();
        size_t done = 0;
        for (unsigned i = 0; i < randomOperations; i++) {
            seed = seed * 6364136223846793005ULL + 1;
            off_t offset = (off_t)((seed >> 20) % (total / randomBlock)) * randomBlock;
            ssize_t n = pread(fd, small, randomBlock, offset);
            if (n > 0) done += (size_t)n;
        }
        double randomReadSeconds = NowSeconds() - start;
        PearlEmit(emit, @"UFS 随机 4K 读 %u 次: %@  %@", randomOperations,
            FormatMBs((double)done, randomReadSeconds), FormatIOPS(randomOperations, randomReadSeconds));
        free(small);
        close(fd);
    }

    // Random 4K write
    fd = open(path.fileSystemRepresentation, O_RDWR);
    if (fd >= 0) {
        fcntl(fd, F_NOCACHE, 1);
        void *small = malloc(randomBlock);
        memset(small, 0x3C, randomBlock);
        uint64_t seed = 0x87654321;
        start = NowSeconds();
        size_t done = 0;
        for (unsigned i = 0; i < randomOperations; i++) {
            seed = seed * 6364136223846793005ULL + 1;
            off_t offset = (off_t)((seed >> 20) % (total / randomBlock)) * randomBlock;
            if (PearlWriteFull(fd, small, randomBlock, offset)) done += randomBlock;
        }
        fcntl(fd, F_FULLFSYNC);
        double randomWriteSeconds = NowSeconds() - start;
        PearlEmit(emit, @"UFS 随机 4K 写 %u 次: %@  %@", randomOperations,
            FormatMBs((double)done, randomWriteSeconds), FormatIOPS(randomOperations, randomWriteSeconds));
        free(small);
        close(fd);
    }

    unlink(path.fileSystemRepresentation);
    free(buffer);
}

#pragma mark - GPU

static void PearlRunGPU(PearlBenchLogBlock emit)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) { PearlEmit(emit, @"GPU: Metal 设备不可用"); return; }
    PearlEmit(emit, @"GPU: %@  unified=%d  maxBuffer=%.1f MiB",
        device.name, (int)device.hasUnifiedMemory,
        device.maxBufferLength / 1048576.0);

    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) { PearlEmit(emit, @"GPU: 无法创建命令队列"); return; }

    // Unified-memory / VRAM bandwidth: private buffer blit copy, read+write.
    const NSUInteger bytes = (NSUInteger)128 * 1024 * 1024;
    id<MTLBuffer> source = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> destination = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    if (source && destination) {
        // Warm-up
        id<MTLCommandBuffer> warm = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [warm blitCommandEncoder];
        [blit copyFromBuffer:source sourceOffset:0 toBuffer:destination destinationOffset:0 size:16 * 1024 * 1024];
        [blit endEncoding];
        [warm commit];
        [warm waitUntilCompleted];

        double best = 0;
        double gpuBest = 0;
        for (int i = 0; i < 5; i++) {
            @autoreleasepool {
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
                double start = NowSeconds();
                [encoder copyFromBuffer:source sourceOffset:0 toBuffer:destination destinationOffset:0 size:bytes];
                [encoder endEncoding];
                [command commit];
                [command waitUntilCompleted];
                double elapsed = NowSeconds() - start;
                double bandwidth = (double)bytes * 2.0 / elapsed / 1e9; // read + write
                if (bandwidth > best) best = bandwidth;
                if (command.GPUEndTime > command.GPUStartTime)
                    gpuBest = (command.GPUEndTime - command.GPUStartTime) * 1000.0;
            }
        }
        PearlEmit(emit, @"显存/统一内存带宽 (GPU blit 128 MiB 读+写): %.2f GB/s", best);
        if (gpuBest > 0) PearlEmit(emit, @"GPU busy (blit): %.2f ms", gpuBest);
    } else {
        PearlEmit(emit, @"显存带宽: 无法创建 128 MiB Metal 缓冲区");
    }

    // GPU FP32: MPS matrix multiplication, 2*N^3 FLOPs.
    @try {
        const int N = 1024;
        NSUInteger matrixBytes = (NSUInteger)N * N * sizeof(float);
        id<MTLBuffer> a = [device newBufferWithLength:matrixBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [device newBufferWithLength:matrixBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> c = [device newBufferWithLength:matrixBytes options:MTLResourceStorageModeShared];
        if (!a || !b || !c) { PearlEmit(emit, @"GPU FP32: 无法分配矩阵缓冲区"); return; }
        float *pa = a.contents, *pb = b.contents;
        for (NSUInteger i = 0; i < (NSUInteger)N * N; i++) {
            pa[i] = (float)((i * 17) % 101) / 101.0f;
            pb[i] = (float)((i * 31) % 97) / 97.0f;
        }
        MPSMatrixDescriptor *descriptor = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N
                                                                              rowBytes:(NSUInteger)N * sizeof(float)
                                                                              dataType:MPSDataTypeFloat32];
        MPSMatrix *matrixA = [[MPSMatrix alloc] initWithBuffer:a descriptor:descriptor];
        MPSMatrix *matrixB = [[MPSMatrix alloc] initWithBuffer:b descriptor:descriptor];
        MPSMatrix *matrixC = [[MPSMatrix alloc] initWithBuffer:c descriptor:descriptor];
        MPSMatrixMultiplication *multiplication = [[MPSMatrixMultiplication alloc] initWithDevice:device
                                                                                   transposeLeft:NO
                                                                                  transposeRight:NO
                                                                                      resultRows:N
                                                                                   resultColumns:N
                                                                                 interiorColumns:N
                                                                                           alpha:1.0
                                                                                            beta:0.0];
        // Warm-up with a small multiplication.
        id<MTLCommandBuffer> warm = [queue commandBuffer];
        [multiplication encodeToCommandBuffer:warm leftMatrix:matrixA rightMatrix:matrixB resultMatrix:matrixC];
        [warm commit];
        [warm waitUntilCompleted];

        double best = 0;
        double gpuMs = 0;
        for (int i = 0; i < 3; i++) {
            id<MTLCommandBuffer> command = [queue commandBuffer];
            double start = NowSeconds();
            [multiplication encodeToCommandBuffer:command leftMatrix:matrixA rightMatrix:matrixB resultMatrix:matrixC];
            [command commit];
            [command waitUntilCompleted];
            double elapsed = NowSeconds() - start;
            double gflops = (2.0 * N * N * N) / elapsed / 1e9;
            if (gflops > best) best = gflops;
            if (command.GPUEndTime > command.GPUStartTime)
                gpuMs = (command.GPUEndTime - command.GPUStartTime) * 1000.0;
        }
        PearlEmit(emit, @"GPU FP32 矩阵乘 1024³: %.2f GFLOPS", best);
        if (gpuMs > 0) PearlEmit(emit, @"GPU busy (MPS 1024³): %.2f ms", gpuMs);
    } @catch (NSException *exception) {
        PearlEmit(emit, @"GPU FP32: MPS 不可用 (%@)", exception.reason ?: @"unknown");
    }
}

#pragma mark - Public

@implementation PearlBenchmarks

+ (void)runAllWithLog:(PearlBenchLogBlock)emit
{
    if (!emit) return;
    PearlEmit(emit, @"Pearl 基准测试开始");
    PearlEmit(emit, @"内核: %@", [[NSProcessInfo processInfo] operatingSystemVersionString]);

    PearlTelemetry *telemetry = PearlTelemetry.shared;
    [telemetry refresh];
    PearlEmit(emit, @"%@", telemetry.socText);
    PearlEmit(emit, @"%@", telemetry.cpuFrequencyText);
    PearlEmit(emit, @"%@", telemetry.gpuFrequencyText);
    PearlEmit(emit, @"%@", telemetry.gpuDeviceText);
    PearlEmit(emit, @"%@", telemetry.cpuLoadText);
    PearlEmit(emit, @"%@", telemetry.memoryText);
    PearlEmit(emit, @"\n===== IOKit / Metal =====");
    PearlEmit(emit, @"%@", telemetry.iokitDump);

    int ncpu = (int)MAX(1ULL, SysctlU64Value("hw.ncpu"));
    int workers = MIN(ncpu, 8);

    PearlEmit(emit, @"\n===== CPU =====");
    uint64_t checksum = 0;
    double single = PearlRunFP(1, 1.2, &checksum);
    PearlEmit(emit, @"CPU FP32 单线程: %.2f GFLOPS (checksum=%llu)", single, (unsigned long long)checksum);
    double multi = PearlRunFP(workers, 1.5, &checksum);
    PearlEmit(emit, @"CPU FP32 %d 线程: %.2f GFLOPS", workers, multi);

    double gops = 0;
    PearlRunInteger(1, 1.0, &gops, &checksum);
    PearlEmit(emit, @"CPU 64-bit 整数单线程: %.2f GOPS", gops);
    PearlRunInteger(workers, 1.2, &gops, &checksum);
    PearlEmit(emit, @"CPU 64-bit 整数 %d 线程: %.2f GOPS", workers, gops);

    PearlEmit(emit, @"\n===== RAM =====");
    size_t ramBytes = (size_t)256 * 1024 * 1024;
    PearlEmit(emit, @"RAM memset 单线程 256 MiB: %.2f GB/s", PearlMemsetBandwidth(ramBytes, 1));
    PearlEmit(emit, @"RAM memset %d 线程 256 MiB: %.2f GB/s", workers, PearlMemsetBandwidth(ramBytes, workers));
    PearlEmit(emit, @"RAM memcpy 单线程 256 MiB (读+写): %.2f GB/s", PearlMemcpyBandwidth(ramBytes, 1));
    PearlEmit(emit, @"RAM memcpy %d 线程 256 MiB (读+写): %.2f GB/s", workers, PearlMemcpyBandwidth(ramBytes, workers));

    PearlEmit(emit, @"\n===== UFS =====");
    PearlRunStorage(emit);

    PearlEmit(emit, @"\n===== GPU =====");
    PearlRunGPU(emit);

    [telemetry refresh];
    PearlEmit(emit, @"\n===== 结束 =====");
    PearlEmit(emit, @"%@", telemetry.cpuLoadText);
    PearlEmit(emit, @"%@", telemetry.memoryText);
    PearlEmit(emit, @"提示: 2D/3D 动画页的 HUD 会显示实时 FPS、CPU 负载和可用频率。");
}

@end
