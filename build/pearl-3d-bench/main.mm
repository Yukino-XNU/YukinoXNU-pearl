// SPDX-License-Identifier: MIT
// Pearl3DBench: Native iOS 16 Metal 3D GPU + 120 Hz Display Smoothness Benchmark
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <simd/simd.h>
#include <math.h>
#include <stdint.h>
#include <vector>
#include <algorithm>

struct Vertex3D {
    simd_float3 pos;
    simd_float3 norm;
    simd_float3 color;
};

struct Uniforms {
    simd_float4x4 mvp;
    simd_float4x4 model;
    simd_float3 lightDir;
    float time;
    simd_float3 camPos;
    float pad;
};

struct MotionUniforms {
    float xFull;     // Smooth every-frame bar X in NDC [-0.9, 0.9]
    float xHalf;     // 60 Hz reference bar X (updates every 2nd frame)
    float strobe;    // Alternates 0 / 1 every rendered frame
    float aspect;
};

static NSString *const kShaderSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float3 pos   [[attribute(0)]];
    float3 norm  [[attribute(1)]];
    float3 color [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float3 worldPos;
    float3 normal;
    float3 color;
};

struct Uniforms {
    float4x4 mvp;
    float4x4 model;
    float3 lightDir;
    float time;
    float3 camPos;
    float pad;
};

vertex VertexOut vert3D(VertexIn in [[stage_in]],
                        constant Uniforms &u [[buffer(1)]]) {
    VertexOut out;
    float4 wp = u.model * float4(in.pos, 1.0);
    out.position = u.mvp * float4(in.pos, 1.0);
    out.worldPos = wp.xyz;
    out.normal = normalize((u.model * float4(in.norm, 0.0)).xyz);
    out.color = in.color;
    return out;
}

fragment float4 frag3D(VertexOut in [[stage_in]],
                       constant Uniforms &u [[buffer(1)]]) {
    float3 N = normalize(in.normal);
    float3 L = normalize(u.lightDir);
    float3 V = normalize(u.camPos - in.worldPos);
    float3 H = normalize(L + V);

    float diff = max(dot(N, L), 0.0);
    float spec = pow(max(dot(N, H), 0.0), 48.0);
    float rim  = pow(1.0 - max(dot(N, V), 0.0), 3.0);

    float3 ambient = 0.14 * in.color;
    float3 diffuse = diff * in.color;
    float3 specular = spec * float3(0.85, 0.92, 1.0);
    float3 rimCol = rim * float3(0.25, 0.65, 1.0) * 0.55;

    float3 col = ambient + diffuse + specular + rimCol;
    return float4(saturate(col), 1.0);
}

struct MotionUniforms {
    float xFull;
    float xHalf;
    float strobe;
    float aspect;
};

struct QuadOut {
    float4 position [[position]];
    float2 uv;
};

vertex QuadOut vertMotion(uint vid [[vertex_id]]) {
    const float2 pts[6] = {
        float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0),
        float2(-1.0,  1.0), float2(1.0, -1.0), float2( 1.0, 1.0)
    };
    QuadOut out;
    // Occupies bottom 20% of NDC: y in [-0.94, -0.58]
    float2 p = pts[vid];
    out.position = float4(p.x, -0.76 + p.y * 0.18, 0.0, 1.0);
    out.uv = p * 0.5 + 0.5;
    return out;
}

fragment float4 fragMotion(QuadOut in [[stage_in]],
                           constant MotionUniforms &m [[buffer(0)]]) {
    float2 uv = in.uv;
    float3 bg = float3(0.06, 0.08, 0.12);

    // Track grid lines
    float gx = abs(fract(uv.x * 16.0) - 0.5);
    if (gx < 0.025) bg += float3(0.06, 0.08, 0.10);

    // Divider line
    if (abs(uv.y - 0.5) < 0.015) return float4(0.35, 0.42, 0.52, 0.92);

    // Top lane (uv.y > 0.5): Full-rate gliding bar (120 Hz target)
    float uFull = m.xFull * 0.5 + 0.5;
    if (uv.y > 0.54 && uv.y < 0.94) {
        float d = abs(uv.x - uFull);
        if (d < 0.045) {
            float stripe = step(0.5, fract((uv.x - uFull) * 40.0 + 0.5));
            float3 c = mix(float3(0.15, 0.95, 0.55), float3(0.95, 1.0, 0.95), stripe * 0.45);
            return float4(c, 1.0);
        }
    }

    // Bottom lane (uv.y < 0.5): Half-rate reference bar (60 Hz step)
    float uHalf = m.xHalf * 0.5 + 0.5;
    if (uv.y > 0.06 && uv.y < 0.46) {
        float d = abs(uv.x - uHalf);
        if (d < 0.045) {
            float stripe = step(0.5, fract((uv.x - uHalf) * 40.0 + 0.5));
            float3 c = mix(float3(1.0, 0.55, 0.15), float3(1.0, 0.95, 0.85), stripe * 0.45);
            return float4(c, 1.0);
        }
    }

    // Top-right 1-frame strobe square (flickers every rendered frame)
    if (uv.x > 0.92 && uv.y > 0.72) {
        return float4(m.strobe > 0.5 ? float3(1.0, 1.0, 1.0) : float3(0.1, 0.1, 0.1), 1.0);
    }

    return float4(bg, 0.88);
}
)MSL";

static simd_float4x4 makePerspective(float fovyRad, float aspect, float nearZ, float farZ) {
    float ys = 1.0f / tanf(fovyRad * 0.5f);
    float xs = ys / aspect;
    float zs = farZ / (nearZ - farZ);
    return (simd_float4x4){{
        { xs, 0,  0,  0 },
        { 0,  ys, 0,  0 },
        { 0,  0,  zs, -1 },
        { 0,  0,  nearZ * zs, 0 }
    }};
}

static simd_float4x4 makeTranslation(float x, float y, float z) {
    return (simd_float4x4){{
        { 1, 0, 0, 0 },
        { 0, 1, 0, 0 },
        { 0, 0, 1, 0 },
        { x, y, z, 1 }
    }};
}

static simd_float4x4 makeRotation(float angle, simd_float3 axis) {
    axis = simd_normalize(axis);
    float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    float x = axis.x, y = axis.y, z = axis.z;
    return (simd_float4x4){{
        { t*x*x + c,   t*x*y + s*z, t*x*z - s*y, 0 },
        { t*x*y - s*z, t*y*y + c,   t*y*z + s*x, 0 },
        { t*x*z + s*y, t*y*z - s*x, t*z*z + c,   0 },
        { 0,           0,           0,           1 }
    }};
}

static simd_float3 hsv2rgb(float h, float s, float v) {
    float c = v * s;
    float hp = fmodf(h * 6.0f, 6.0f);
    if (hp < 0) hp += 6.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    simd_float3 rgb;
    if (hp < 1) rgb = {c, x, 0};
    else if (hp < 2) rgb = {x, c, 0};
    else if (hp < 3) rgb = {0, c, x};
    else if (hp < 4) rgb = {0, x, c};
    else if (hp < 5) rgb = {x, 0, c};
    else rgb = {c, 0, x};
    return rgb + (v - c);
}

static simd_float3 torusKnotPoint(float u, float p, float q, float R, float rAmp) {
    float cu = cosf(q * u), su = sinf(q * u);
    float cp = cosf(p * u), sp = sinf(p * u);
    float rad = R + rAmp * cu;
    return (simd_float3){ rad * cp, rad * sp, rAmp * su };
}

static void buildTorusKnot(int segU, int segV, std::vector<Vertex3D> &verts, std::vector<uint32_t> &indices) {
    verts.clear();
    indices.clear();
    const float p = 2.0f, q = 3.0f, R = 1.15f, rAmp = 0.45f, tubeR = 0.24f;
    const float twoPi = 2.0f * (float)M_PI;

    verts.reserve((size_t)(segU + 1) * (segV + 1));
    for (int i = 0; i <= segU; ++i) {
        float u = twoPi * (float)i / (float)segU;
        simd_float3 c = torusKnotPoint(u, p, q, R, rAmp);
        simd_float3 cNext = torusKnotPoint(u + 0.002f, p, q, R, rAmp);
        simd_float3 T = simd_normalize(cNext - c);
        simd_float3 up = (fabsf(T.y) < 0.9f) ? (simd_float3){0, 1, 0} : (simd_float3){1, 0, 0};
        simd_float3 N = simd_normalize(simd_cross(T, up));
        simd_float3 B = simd_normalize(simd_cross(T, N));
        simd_float3 col = hsv2rgb((float)i / (float)segU, 0.78f, 0.95f);

        for (int j = 0; j <= segV; ++j) {
            float v = twoPi * (float)j / (float)segV;
            simd_float3 nrm = simd_normalize(cosf(v) * N + sinf(v) * B);
            simd_float3 pos = c + tubeR * nrm;
            verts.push_back({pos, nrm, col});
        }
    }

    indices.reserve((size_t)segU * segV * 6);
    int stride = segV + 1;
    for (int i = 0; i < segU; ++i) {
        for (int j = 0; j < segV; ++j) {
            uint32_t a = (uint32_t)(i * stride + j);
            uint32_t b = (uint32_t)((i + 1) * stride + j);
            uint32_t c = (uint32_t)((i + 1) * stride + (j + 1));
            uint32_t d = (uint32_t)(i * stride + (j + 1));
            indices.push_back(a); indices.push_back(b); indices.push_back(c);
            indices.push_back(a); indices.push_back(c); indices.push_back(d);
        }
    }
}

@interface MetalCanvasView : UIView
@property (nonatomic, readonly) CAMetalLayer *metalLayer;
@end

@implementation MetalCanvasView
+ (Class)layerClass { return [CAMetalLayer class]; }
- (CAMetalLayer *)metalLayer { return (CAMetalLayer *)self.layer; }
@end

@interface BenchViewController : UIViewController
@end

@implementation BenchViewController {
    MetalCanvasView *_canvas;
    UILabel *_hudLabel;
    UILabel *_laneLabel;
    UIButton *_hzButton;
    UIButton *_loadButton;

    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipe3D;
    id<MTLRenderPipelineState> _pipeMotion;
    id<MTLDepthStencilState> _depthState;
    id<MTLTexture> _depthTex;
    id<MTLBuffer> _vbuf;
    id<MTLBuffer> _ibuf;
    NSUInteger _indexCount;
    NSUInteger _triCount;

    CADisplayLink *_displayLink;
    int _targetHz;        // 120 or 60
    int _loadLevel;       // 0 = Light (~4K), 1 = Med (~24K), 2 = Heavy (~80K)

    CFTimeInterval _startTime;
    CFTimeInterval _lastFrameTime;
    CFTimeInterval _lastHudTime;
    uint64_t _frameCounter;
    uint64_t _windowFrames;
    uint64_t _droppedFrames;
    double _gpuMsAccum;
    uint64_t _gpuMsSamples;
    double _encMsAccum;
    std::vector<double> _frameDtMs;

    float _rotX, _rotY;
    float _velX, _velY;
    CGPoint _lastTouch;
    BOOL _touching;
    float _motionPhase;
    float _lastHalfX;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithRed:0.04 green:0.06 blue:0.10 alpha:1.0];

    _targetHz = 120;
    _loadLevel = 0;
    _velY = 0.9f;
    _velX = 0.45f;
    _frameDtMs.reserve(256);

    _canvas = [[MetalCanvasView alloc] initWithFrame:self.view.bounds];
    _canvas.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [self.view addSubview:_canvas];

    _hudLabel = [UILabel new];
    _hudLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _hudLabel.numberOfLines = 0;
    _hudLabel.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightSemibold];
    _hudLabel.textColor = [UIColor colorWithRed:0.88 green:0.98 blue:0.92 alpha:1.0];
    _hudLabel.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.55];
    _hudLabel.layer.cornerRadius = 10;
    _hudLabel.layer.masksToBounds = YES;
    _hudLabel.text = @" 初始化 Mali-G610 Metal... ";
    [self.view addSubview:_hudLabel];

    _laneLabel = [UILabel new];
    _laneLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _laneLabel.numberOfLines = 2;
    _laneLabel.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightMedium];
    _laneLabel.textColor = [UIColor colorWithWhite:0.9 alpha:0.9];
    _laneLabel.text = @"绿条 = 全速每帧渲染 (目标 120Hz)   右上角方块 = 逐帧闪烁\n橙条 = 隔帧 60Hz 对照组（肉眼直接对比流畅度）";
    [self.view addSubview:_laneLabel];

    _hzButton = [UIButton buttonWithType:UIButtonTypeSystem];
    _hzButton.translatesAutoresizingMaskIntoConstraints = NO;
    _hzButton.backgroundColor = [UIColor colorWithRed:0.12 green:0.45 blue:0.85 alpha:0.85];
    [_hzButton setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    _hzButton.titleLabel.font = [UIFont boldSystemFontOfSize:15];
    _hzButton.layer.cornerRadius = 10;
    [_hzButton setTitle:@"刷新率: 120 Hz" forState:UIControlStateNormal];
    [_hzButton addTarget:self action:@selector(toggleHz) forControlEvents:UIControlEventTouchUpInside];

    _loadButton = [UIButton buttonWithType:UIButtonTypeSystem];
    _loadButton.translatesAutoresizingMaskIntoConstraints = NO;
    _loadButton.backgroundColor = [UIColor colorWithRed:0.18 green:0.58 blue:0.35 alpha:0.85];
    [_loadButton setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    _loadButton.titleLabel.font = [UIFont boldSystemFontOfSize:15];
    _loadButton.layer.cornerRadius = 10;
    [_loadButton setTitle:@"负载: 轻 (4K ▲)" forState:UIControlStateNormal];
    [_loadButton addTarget:self action:@selector(toggleLoad) forControlEvents:UIControlEventTouchUpInside];

    UIStackView *bar = [[UIStackView alloc] initWithArrangedSubviews:@[_hzButton, _loadButton]];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    bar.axis = UILayoutConstraintAxisHorizontal;
    bar.distribution = UIStackViewDistributionFillEqually;
    bar.spacing = 12;
    [self.view addSubview:bar];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [_hudLabel.topAnchor constraintEqualToAnchor:safe.topAnchor constant:8],
        [_hudLabel.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_hudLabel.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [bar.topAnchor constraintEqualToAnchor:_hudLabel.bottomAnchor constant:10],
        [bar.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [bar.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [bar.heightAnchor constraintEqualToConstant:42],
        [_laneLabel.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:14],
        [_laneLabel.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-14],
        [_laneLabel.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-195],
    ]];

    if (![self setupMetal]) {
        return;
    }

    _startTime = CACurrentMediaTime();
    _lastFrameTime = _startTime;
    _lastHudTime = _startTime;

    _displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(renderFrame:)];
    [self applyFrameRate];
    [_displayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (BOOL)setupMetal {
    _device = MTLCreateSystemDefaultDevice();
    if (!_device) {
        _hudLabel.text = @" 错误: MTLCreateSystemDefaultDevice() 返回 nil！";
        return NO;
    }
    _queue = [_device newCommandQueue];

    CAMetalLayer *layer = _canvas.metalLayer;
    layer.device = _device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = YES;
    layer.contentsScale = UIScreen.mainScreen.scale;

    NSError *err = nil;
    id<MTLLibrary> lib = nil;
    const MTLLanguageVersion versions[] = {
        MTLLanguageVersion2_4, MTLLanguageVersion2_3, MTLLanguageVersion2_2,
        MTLLanguageVersion2_1, MTLLanguageVersion2_0
    };
    for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]) && !lib; ++i) {
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = versions[i];
        err = nil;
        lib = [_device newLibraryWithSource:kShaderSource options:opts error:&err];
    }
    if (!lib) {
        _hudLabel.text = [NSString stringWithFormat:@" Shader 编译失败: %@", err.localizedDescription ?: @"unknown"];
        return NO;
    }

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3;
    vd.attributes[0].offset = offsetof(Vertex3D, pos);
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat3;
    vd.attributes[1].offset = offsetof(Vertex3D, norm);
    vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatFloat3;
    vd.attributes[2].offset = offsetof(Vertex3D, color);
    vd.attributes[2].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(Vertex3D);

    MTLRenderPipelineDescriptor *pd3 = [MTLRenderPipelineDescriptor new];
    pd3.vertexFunction = [lib newFunctionWithName:@"vert3D"];
    pd3.fragmentFunction = [lib newFunctionWithName:@"frag3D"];
    pd3.vertexDescriptor = vd;
    pd3.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd3.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    _pipe3D = [_device newRenderPipelineStateWithDescriptor:pd3 error:&err];
    if (!_pipe3D) {
        _hudLabel.text = [NSString stringWithFormat:@" 3D 管线失败: %@", err.localizedDescription ?: @"unknown"];
        return NO;
    }

    MTLRenderPipelineDescriptor *pdM = [MTLRenderPipelineDescriptor new];
    pdM.vertexFunction = [lib newFunctionWithName:@"vertMotion"];
    pdM.fragmentFunction = [lib newFunctionWithName:@"fragMotion"];
    pdM.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pdM.colorAttachments[0].blendingEnabled = YES;
    pdM.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pdM.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pdM.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    _pipeMotion = [_device newRenderPipelineStateWithDescriptor:pdM error:&err];
    if (!_pipeMotion) {
        _hudLabel.text = [NSString stringWithFormat:@" Motion 管线失败: %@", err.localizedDescription ?: @"unknown"];
        return NO;
    }

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    _depthState = [_device newDepthStencilStateWithDescriptor:dsd];

    [self rebuildMesh];
    return YES;
}

- (void)rebuildMesh {
    int segU = 128, segV = 16; // 4,096 tris
    if (_loadLevel == 1) { segU = 320; segV = 38; } // ~24,320 tris
    else if (_loadLevel == 2) { segU = 640; segV = 64; } // ~81,920 tris

    std::vector<Vertex3D> verts;
    std::vector<uint32_t> indices;
    buildTorusKnot(segU, segV, verts, indices);
    _indexCount = indices.size();
    _triCount = _indexCount / 3;
    _vbuf = [_device newBufferWithBytes:verts.data()
                                 length:verts.size() * sizeof(Vertex3D)
                                options:MTLResourceStorageModeShared];
    _ibuf = [_device newBufferWithBytes:indices.data()
                                 length:indices.size() * sizeof(uint32_t)
                                options:MTLResourceStorageModeShared];
}

- (void)applyFrameRate {
    if (@available(iOS 15.0, *)) {
        float hz = (float)_targetHz;
        _displayLink.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    } else {
        _displayLink.preferredFramesPerSecond = _targetHz;
    }
}

- (void)toggleHz {
    _targetHz = (_targetHz == 120) ? 60 : 120;
    [_hzButton setTitle:[NSString stringWithFormat:@"刷新率: %d Hz", _targetHz]
               forState:UIControlStateNormal];
    [self applyFrameRate];
    _droppedFrames = 0;
}

- (void)toggleLoad {
    _loadLevel = (_loadLevel + 1) % 3;
    NSArray<NSString *> *titles = @[@"负载: 轻 (4K ▲)", @"负载: 中 (24K ▲)", @"负载: 重 (82K ▲)"];
    [_loadButton setTitle:titles[_loadLevel] forState:UIControlStateNormal];
    [self rebuildMesh];
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *t = [touches anyObject];
    _lastTouch = [t locationInView:self.view];
    _touching = YES;
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *t = [touches anyObject];
    CGPoint cur = [t locationInView:self.view];
    float dx = (float)(cur.x - _lastTouch.x);
    float dy = (float)(cur.y - _lastTouch.y);
    _rotY += dx * 0.012f;
    _rotX += dy * 0.012f;
    _velY = dx * 0.15f;
    _velX = dy * 0.15f;
    _lastTouch = cur;
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { _touching = NO; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { _touching = NO; }

- (void)ensureDepthSize:(CGSize)size {
    NSUInteger w = (NSUInteger)size.width;
    NSUInteger h = (NSUInteger)size.height;
    if (w == 0 || h == 0) return;
    if (_depthTex && _depthTex.width == w && _depthTex.height == h) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    _depthTex = [_device newTextureWithDescriptor:td];
}

- (void)renderFrame:(CADisplayLink *)link {
    CFTimeInterval now = CACurrentMediaTime();
    double dt = now - _lastFrameTime;
    _lastFrameTime = now;
    if (dt <= 0.0 || dt > 1.0) dt = 1.0 / 120.0;

    double dtMs = dt * 1000.0;
    _frameDtMs.push_back(dtMs);
    if (dtMs > (_targetHz == 120 ? 10.5 : 19.5)) _droppedFrames++;

    if (!_touching) {
        _rotY += _velY * (float)dt;
        _rotX += _velX * (float)dt;
        // Gently damp back to steady spin
        _velY = _velY * 0.985f + 0.9f * 0.015f;
        _velX = _velX * 0.985f + 0.45f * 0.015f;
    }

    _motionPhase += (float)dt * 1.15f;
    float xFull = sinf(_motionPhase * (float)M_PI) * 0.85f;
    if ((_frameCounter & 1ULL) == 0ULL) _lastHalfX = xFull;

    CAMetalLayer *layer = _canvas.metalLayer;
    CGSize ptSize = _canvas.bounds.size;
    CGFloat scale = UIScreen.mainScreen.scale;
    CGSize pxSize = CGSizeMake(round(ptSize.width * scale), round(ptSize.height * scale));
    if (pxSize.width <= 0 || pxSize.height <= 0) return;
    if (!CGSizeEqualToSize(layer.drawableSize, pxSize)) {
        layer.drawableSize = pxSize;
    }
    [self ensureDepthSize:pxSize];

    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) return;

    CFTimeInterval encStart = CACurrentMediaTime();
    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = drawable.texture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1.0);
    rpd.depthAttachment.texture = _depthTex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;

    float aspect = (float)(pxSize.width / pxSize.height);
    simd_float4x4 proj = makePerspective(0.85f, aspect, 0.1f, 50.0f);
    simd_float4x4 view = makeTranslation(0.0f, 0.35f, -5.2f);
    simd_float4x4 model = simd_mul(makeRotation(_rotY, (simd_float3){0, 1, 0}),
                                   makeRotation(_rotX, (simd_float3){1, 0, 0}));
    Uniforms u;
    u.model = model;
    u.mvp = simd_mul(proj, simd_mul(view, model));
    u.lightDir = (simd_float3){0.55f, 0.85f, 0.65f};
    u.time = (float)(now - _startTime);
    u.camPos = (simd_float3){0.0f, -0.35f, 5.2f};
    u.pad = 0.0f;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:_pipe3D];
    [enc setDepthStencilState:_depthState];
    [enc setCullMode:MTLCullModeBack];
    [enc setVertexBuffer:_vbuf offset:0 atIndex:0];
    [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
    [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                    indexCount:_indexCount
                     indexType:MTLIndexTypeUInt32
                   indexBuffer:_ibuf
             indexBufferOffset:0];

    MotionUniforms mu;
    mu.xFull = xFull;
    mu.xHalf = _lastHalfX;
    mu.strobe = (_frameCounter & 1ULL) ? 1.0f : 0.0f;
    mu.aspect = aspect;
    [enc setRenderPipelineState:_pipeMotion];
    [enc setCullMode:MTLCullModeNone];
    [enc setFragmentBytes:&mu length:sizeof(mu) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    [enc endEncoding];
    [cb presentDrawable:drawable];

    __weak BenchViewController *weakSelf = self;
    CFTimeInterval commitTs = CACurrentMediaTime();
    [cb addCompletedHandler:^(id<MTLCommandBuffer> buf) {
        CFTimeInterval doneTs = CACurrentMediaTime();
        double ms = (buf.GPUEndTime > buf.GPUStartTime)
            ? (buf.GPUEndTime - buf.GPUStartTime) * 1000.0
            : (doneTs - commitTs) * 1000.0;
        BenchViewController *s = weakSelf;
        if (s) {
            s->_gpuMsAccum += ms;
            s->_gpuMsSamples++;
        }
    }];
    [cb commit];
    _encMsAccum += (CACurrentMediaTime() - encStart) * 1000.0;

    _frameCounter++;
    _windowFrames++;

    double elapsed = now - _lastHudTime;
    if (elapsed >= 0.5) {
        double fps = (double)_windowFrames / elapsed;
        double avgMs = 1000.0 / (fps > 0.1 ? fps : 0.1);
        double p99 = avgMs;
        if (!_frameDtMs.empty()) {
            std::sort(_frameDtMs.begin(), _frameDtMs.end());
            size_t idx = (size_t)((double)_frameDtMs.size() * 0.99);
            if (idx >= _frameDtMs.size()) idx = _frameDtMs.size() - 1;
            p99 = _frameDtMs[idx];
        }
        double gpuMs = _gpuMsSamples ? (_gpuMsAccum / (double)_gpuMsSamples) : 0.0;
        double encMs = _windowFrames ? (_encMsAccum / (double)_windowFrames) : 0.0;
        NSInteger maxScreenHz = UIScreen.mainScreen.maximumFramesPerSecond;

        _hudLabel.text = [NSString stringWithFormat:
            @" 实测 FPS: %5.1f  | 帧间隔: %4.1f ms (P99: %4.1f ms)\n"
            @" GPU/回调: %4.1f ms | 编码: %3.1f ms | 掉帧: %llu\n"
            @" UIScreen Max: %ld Hz | 目标: %d Hz | 三角形: %lu\n"
            @" GPU: %@",
            fps, avgMs, p99, gpuMs, encMs, (unsigned long long)_droppedFrames,
            (long)maxScreenHz, _targetHz, (unsigned long)_triCount,
            _device.name ?: @"Metal"];

        _windowFrames = 0;
        _gpuMsAccum = 0.0;
        _gpuMsSamples = 0;
        _encMsAccum = 0.0;
        _frameDtMs.clear();
        _lastHudTime = now;
    }
}

- (UIStatusBarStyle)preferredStatusBarStyle { return UIStatusBarStyleLightContent; }
@end

@interface BenchAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation BenchAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [BenchViewController new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([BenchAppDelegate class]));
    }
}
