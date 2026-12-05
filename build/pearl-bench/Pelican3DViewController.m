#import "Pelican3DViewController.h"
#import "HUDView.h"
#import "SceneKitHelpers.h"
#import <SceneKit/SceneKit.h>
#import <Metal/Metal.h>

@interface Pelican3DViewController () <SCNSceneRendererDelegate>
@end

@implementation Pelican3DViewController {
    SCNView *_sceneView;
    HUDView *_hud;
    NSTimer *_hudTimer;
    NSTimeInterval _lastFrameTime;
    unsigned long long _frames;
    double _fps;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.title = @"3D 鹈鹕";
    self.view.backgroundColor = [UIColor blackColor];
    if (MTLCreateSystemDefaultDevice() == nil) {
        UILabel *message = [[UILabel alloc] initWithFrame:CGRectZero];
        message.translatesAutoresizingMaskIntoConstraints = NO;
        message.text = @"Metal 设备不可用\n3D 鹈鹕需要 GPU 沙箱授权";
        message.numberOfLines = 0;
        message.textAlignment = NSTextAlignmentCenter;
        message.textColor = [UIColor colorWithWhite:0.92 alpha:1.0];
        message.font = [UIFont systemFontOfSize:16 weight:UIFontWeightMedium];
        [self.view addSubview:message];
        [NSLayoutConstraint activateConstraints:@[
            [message.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
            [message.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
            [message.leadingAnchor constraintGreaterThanOrEqualToAnchor:self.view.leadingAnchor constant:24],
            [message.trailingAnchor constraintLessThanOrEqualToAnchor:self.view.trailingAnchor constant:-24],
        ]];
        return;
    }

    _sceneView = [[SCNView alloc] initWithFrame:self.view.bounds];
    _sceneView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _sceneView.showsStatistics = YES;
    _sceneView.preferredFramesPerSecond = 60;
    _sceneView.antialiasingMode = SCNAntialiasingModeNone;
    _sceneView.autoenablesDefaultLighting = NO;
    _sceneView.allowsCameraControl = YES;
    _sceneView.jitteringEnabled = NO;
    _sceneView.playing = YES;
    _sceneView.rendersContinuously = YES;
    _sceneView.backgroundColor = [UIColor colorWithRed:0.02 green:0.03 blue:0.06 alpha:1.0];
    _sceneView.delegate = self;
    [self.view addSubview:_sceneView];

    [self buildScene];

    _hud = [[HUDView alloc] initWithFrame:CGRectZero];
    _hud.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_hud];

    UIView *bar = [[UIView alloc] initWithFrame:CGRectZero];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    bar.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45];
    bar.layer.cornerRadius = 10;
    [self.view addSubview:bar];
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectZero];
    label.translatesAutoresizingMaskIntoConstraints = NO;
    label.text = @"3D 鹈鹕骑自行车 · 单指旋转 / 双指缩放 · 阴影 + 几何动画";
    label.textColor = [UIColor whiteColor];
    label.font = [UIFont systemFontOfSize:11.5 weight:UIFontWeightMedium];
    label.textAlignment = NSTextAlignmentCenter;
    [bar addSubview:label];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [_hud.topAnchor constraintEqualToAnchor:safe.topAnchor constant:8],
        [_hud.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_hud.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [_hud.heightAnchor constraintEqualToConstant:66],

        [bar.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [bar.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [bar.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-8],
        [bar.heightAnchor constraintEqualToConstant:32],
        [label.leadingAnchor constraintEqualToAnchor:bar.leadingAnchor constant:8],
        [label.trailingAnchor constraintEqualToAnchor:bar.trailingAnchor constant:-8],
        [label.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],
    ]];
}

- (void)viewDidAppear:(BOOL)animated
{
    [super viewDidAppear:animated];
    if (!_hudTimer) {
        _hudTimer = [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(tick) userInfo:nil repeats:YES];
    }
}

- (void)viewWillDisappear:(BOOL)animated
{
    [super viewWillDisappear:animated];
    [_hudTimer invalidate];
    _hudTimer = nil;
}

- (void)tick
{
    _hud.fps = _fps;
    [_hud refresh];
}

- (void)renderer:(id<SCNSceneRenderer>)renderer updateAtTime:(NSTimeInterval)time
{
    _frames++;
    if (_lastFrameTime == 0) _lastFrameTime = time;
    if (time - _lastFrameTime >= 0.5) {
        _fps = _frames / (time - _lastFrameTime);
        _frames = 0;
        _lastFrameTime = time;
    }
}

- (void)buildScene
{
    SCNScene *scene = [SCNScene scene];
    scene.background.contents = [UIColor colorWithRed:0.025 green:0.045 blue:0.075 alpha:1.0];
    scene.fogStartDistance = 12.0;
    scene.fogEndDistance = 26.0;
    scene.fogColor = [UIColor colorWithRed:0.025 green:0.045 blue:0.075 alpha:1.0];

    SCNNode *cameraNode = [SCNNode node];
    SCNCamera *camera = [SCNCamera camera];
    camera.fieldOfView = 52;
    camera.zNear = 0.1;
    camera.zFar = 80;
    camera.wantsHDR = NO;
    camera.wantsExposureAdaptation = NO;
    cameraNode.camera = camera;
    cameraNode.position = SCNVector3Make(0.0, 3.0, 8.2);
    [cameraNode lookAt:SCNVector3Make(0, 1.35, 0) up:SCNVector3Make(0, 1, 0) localFront:SCNVector3Make(0, 0, -1)];
    [scene.rootNode addChildNode:cameraNode];

    SCNNode *ambient = [SCNNode node];
    ambient.light = [SCNLight light];
    ambient.light.type = SCNLightTypeAmbient;
    ambient.light.color = [UIColor colorWithWhite:0.38 alpha:1.0];
    ambient.light.intensity = 550;
    [scene.rootNode addChildNode:ambient];

    SCNNode *key = [SCNNode node];
    key.light = [SCNLight light];
    key.light.type = SCNLightTypeDirectional;
    key.light.color = [UIColor colorWithRed:1.0 green:0.94 blue:0.83 alpha:1.0];
    key.light.intensity = 1050;
    key.light.castsShadow = YES;
    key.light.shadowMode = SCNShadowModeForward;
    key.light.shadowMapSize = CGSizeMake(1024, 1024);
    key.light.shadowSampleCount = 8;
    key.light.shadowRadius = 4.0;
    key.light.orthographicScale = 9.0;
    key.position = SCNVector3Make(5, 9, 7);
    [key lookAt:SCNVector3Zero up:SCNVector3Make(0, 1, 0) localFront:SCNVector3Make(0, 0, -1)];
    [scene.rootNode addChildNode:key];

    SCNNode *rim = [SCNNode node];
    rim.light = [SCNLight light];
    rim.light.type = SCNLightTypeOmni;
    rim.light.color = [UIColor colorWithRed:0.25 green:0.55 blue:1.0 alpha:1.0];
    rim.light.intensity = 700;
    rim.light.attenuationStartDistance = 1.0;
    rim.light.attenuationEndDistance = 18.0;
    rim.position = SCNVector3Make(-4.5, 4.5, -3.5);
    [scene.rootNode addChildNode:rim];

    SCNNode *warm = [SCNNode node];
    warm.light = [SCNLight light];
    warm.light.type = SCNLightTypeOmni;
    warm.light.color = [UIColor colorWithRed:1.0 green:0.55 blue:0.25 alpha:1.0];
    warm.light.intensity = 500;
    warm.light.attenuationStartDistance = 1.0;
    warm.light.attenuationEndDistance = 14.0;
    warm.position = SCNVector3Make(3.5, 1.5, 4.0);
    [scene.rootNode addChildNode:warm];

    SCNFloor *floor = [SCNFloor floor];
    floor.reflectivity = 0.0;
    floor.reflectionFalloffEnd = 0.0;
    SCNMaterial *floorMaterial = [SCNMaterial material];
    floorMaterial.lightingModelName = SCNLightingModelBlinn;
    floorMaterial.diffuse.contents = PearlSCNGridImage();
    floorMaterial.diffuse.wrapS = SCNWrapModeRepeat;
    floorMaterial.diffuse.wrapT = SCNWrapModeRepeat;
    floorMaterial.diffuse.contentsTransform = SCNMatrix4MakeScale(10, 10, 1);
    floorMaterial.doubleSided = YES;
    floor.materials = @[floorMaterial];
    SCNNode *floorNode = [SCNNode nodeWithGeometry:floor];
    floorNode.position = SCNVector3Make(0, -0.02, 0);
    [scene.rootNode addChildNode:floorNode];

    SCNNode *bike = [SCNNode node];
    bike.eulerAngles = SCNVector3Make(0, -0.18, 0);
    [scene.rootNode addChildNode:bike];
    [self buildBikeInNode:bike];

    // Moving road stripes: one period (12 units) is a whole number of stripe gaps.
    for (int row = 0; row < 5; row++) {
        for (int i = 0; i < 8; i++) {
            SCNNode *stripe = PearlSCNBox(0.85, 0.012, 0.08, 0.0,
                                          [UIColor colorWithRed:0.95 green:0.55 blue:0.18 alpha:1.0]);
            stripe.position = SCNVector3Make(-6.0 + i * 1.6, 0.012, -2.0 + row * 1.0);
            stripe.opacity = 0.75;
            [bike.parentNode addChildNode:stripe];
            SCNAction *run = [SCNAction repeatActionForever:[SCNAction sequence:@[
                [SCNAction moveByX:-12.8 y:0 z:0 duration:2.2],
                [SCNAction moveByX:12.8 y:0 z:0 duration:0.0],
            ]]];
            [stripe runAction:run];
        }
    }

    _sceneView.scene = scene;
}

- (SCNNode *)wheelAt:(SCNVector3)position
{
    SCNNode *wheel = [SCNNode node];
    wheel.position = position;

    SCNNode *torus = PearlSCNTorus(0.55, 0.055, [UIColor colorWithWhite:0.10 alpha:1.0]);
    torus.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [wheel addChildNode:torus];

    for (int i = 0; i < 4; i++) {
        SCNNode *spoke = PearlSCNBox(0.028, 1.04, 0.028, 0.004, [UIColor colorWithWhite:0.72 alpha:1.0]);
        spoke.eulerAngles = SCNVector3Make(0, 0, i * M_PI / 4.0);
        [wheel addChildNode:spoke];
    }
    SCNNode *hub = PearlSCNCylinder(0.09, 0.14, [UIColor colorWithWhite:0.82 alpha:1.0]);
    hub.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [wheel addChildNode:hub];

    [wheel runAction:[SCNAction repeatActionForever:[SCNAction rotateByAngle:-2.0 * M_PI
                                                             aroundAxis:SCNVector3Make(0, 0, 1)
                                                               duration:0.9]]];
    return wheel;
}

- (void)buildBikeInNode:(SCNNode *)bike
{
    [bike addChildNode:[self wheelAt:SCNVector3Make(-1.0, 0.55, 0)]];
    [bike addChildNode:[self wheelAt:SCNVector3Make(1.0, 0.55, 0)]];

    UIColor *red = [UIColor colorWithRed:0.86 green:0.15 blue:0.16 alpha:1.0];
    SCNVector3 rearHub = SCNVector3Make(-1.0, 0.55, 0);
    SCNVector3 bottom = SCNVector3Make(0.0, 0.52, 0);
    SCNVector3 seatTop = SCNVector3Make(-0.08, 1.18, 0);
    SCNVector3 frontHub = SCNVector3Make(1.0, 0.55, 0);
    SCNVector3 handle = SCNVector3Make(0.78, 1.42, 0);
    NSArray<NSArray<NSValue *> *> *tubes = @[
        @[[NSValue valueWithSCNVector3:rearHub], [NSValue valueWithSCNVector3:seatTop]],
        @[[NSValue valueWithSCNVector3:rearHub], [NSValue valueWithSCNVector3:bottom]],
        @[[NSValue valueWithSCNVector3:seatTop], [NSValue valueWithSCNVector3:bottom]],
        @[[NSValue valueWithSCNVector3:bottom], [NSValue valueWithSCNVector3:frontHub]],
        @[[NSValue valueWithSCNVector3:seatTop], [NSValue valueWithSCNVector3:handle]],
        @[[NSValue valueWithSCNVector3:handle], [NSValue valueWithSCNVector3:frontHub]],
    ];
    for (NSArray<NSValue *> *tube in tubes) {
        SCNVector3 a = tube[0].SCNVector3Value;
        SCNVector3 b = tube[1].SCNVector3Value;
        [bike addChildNode:PearlSCNCylinderBetween(a, b, 0.042, red)];
    }

    SCNNode *seat = PearlSCNBox(0.42, 0.08, 0.22, 0.04, [UIColor colorWithWhite:0.08 alpha:1.0]);
    seat.position = SCNVector3Make(-0.10, 1.24, 0);
    [bike addChildNode:seat];

    [bike addChildNode:PearlSCNCylinderBetween(SCNVector3Make(0.78, 1.42, -0.25),
                                               SCNVector3Make(0.78, 1.42, 0.25), 0.032,
                                               [UIColor colorWithWhite:0.15 alpha:1.0])];
    [bike addChildNode:PearlSCNCylinderBetween(handle, SCNVector3Make(0.84, 1.56, 0), 0.03,
                                               [UIColor colorWithWhite:0.15 alpha:1.0])];

    SCNNode *chainring = PearlSCNTorus(0.19, 0.025, [UIColor colorWithWhite:0.45 alpha:1.0]);
    chainring.position = bottom;
    chainring.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [bike addChildNode:chainring];

    // Crank and pedals
    SCNNode *crank = [SCNNode node];
    crank.position = bottom;
    [bike addChildNode:crank];
    SCNNode *axle = PearlSCNCylinder(0.038, 0.48, [UIColor colorWithWhite:0.72 alpha:1.0]);
    axle.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [crank addChildNode:axle];
    for (int i = 0; i < 2; i++) {
        CGFloat sign = i == 0 ? 1.0 : -1.0;
        SCNNode *arm = PearlSCNBox(0.055, 0.34, 0.055, 0.01, [UIColor colorWithWhite:0.72 alpha:1.0]);
        arm.position = SCNVector3Make(0, sign * 0.17, 0);
        [crank addChildNode:arm];
        SCNNode *pedal = PearlSCNBox(0.20, 0.035, 0.12, 0.01, [UIColor colorWithWhite:0.12 alpha:1.0]);
        pedal.position = SCNVector3Make(0, sign * 0.34, sign * 0.14);
        [crank addChildNode:pedal];
    }
    [crank runAction:[SCNAction repeatActionForever:[SCNAction rotateByAngle:2.0 * M_PI
                                                            aroundAxis:SCNVector3Make(0, 0, 1)
                                                              duration:1.1]]];

    SCNNode *pelican = [SCNNode node];
    pelican.position = SCNVector3Make(0.0, 1.18, 0.0);
    [bike addChildNode:pelican];

    SCNNode *body = PearlSCNSphere(0.42, [UIColor colorWithRed:0.97 green:0.96 blue:0.91 alpha:1.0]);
    body.scale = SCNVector3Make(1.28, 0.86, 0.82);
    body.position = SCNVector3Make(0, 0.36, 0);
    [pelican addChildNode:body];

    SCNNode *wingL = PearlSCNSphere(0.30, [UIColor colorWithRed:0.80 green:0.81 blue:0.80 alpha:1.0]);
    wingL.scale = SCNVector3Make(0.95, 0.30, 0.18);
    wingL.position = SCNVector3Make(-0.02, 0.40, 0.33);
    wingL.eulerAngles = SCNVector3Make(0, 0, -0.20);
    [pelican addChildNode:wingL];
    SCNNode *wingR = [wingL clone];
    wingR.position = SCNVector3Make(-0.02, 0.40, -0.33);
    [pelican addChildNode:wingR];

    SCNNode *tail = PearlSCNCone(0.04, 0.16, 0.46, [UIColor colorWithRed:0.94 green:0.93 blue:0.88 alpha:1.0]);
    tail.eulerAngles = SCNVector3Make(0, 0, M_PI_2);
    tail.position = SCNVector3Make(-0.55, 0.34, 0);
    [pelican addChildNode:tail];

    [pelican addChildNode:PearlSCNCylinderBetween(SCNVector3Make(0.10, 0.56, 0),
                                                  SCNVector3Make(0.42, 1.06, 0), 0.125,
                                                  [UIColor colorWithRed:0.97 green:0.96 blue:0.91 alpha:1.0])];
    SCNNode *head = PearlSCNSphere(0.22, [UIColor colorWithRed:0.98 green:0.97 blue:0.92 alpha:1.0]);
    head.position = SCNVector3Make(0.46, 1.12, 0);
    [pelican addChildNode:head];

    SCNNode *beak = PearlSCNCone(0.012, 0.13, 0.56, [UIColor colorWithRed:0.98 green:0.56 blue:0.12 alpha:1.0]);
    beak.eulerAngles = SCNVector3Make(0, 0, -M_PI_2);
    beak.position = SCNVector3Make(0.84, 1.08, 0);
    [pelican addChildNode:beak];

    SCNNode *pouch = PearlSCNSphere(1.0, [UIColor colorWithRed:0.98 green:0.70 blue:0.35 alpha:1.0]);
    pouch.scale = SCNVector3Make(0.31, 0.11, 0.15);
    pouch.position = SCNVector3Make(0.72, 0.98, 0);
    [pelican addChildNode:pouch];

    for (int i = 0; i < 2; i++) {
        SCNNode *eye = PearlSCNSphere(0.036, [UIColor colorWithWhite:0.05 alpha:1.0]);
        eye.position = SCNVector3Make(0.55, 1.20, i == 0 ? 0.13 : -0.13);
        [pelican addChildNode:eye];
    }

    for (int i = 0; i < 2; i++) {
        CGFloat z = i == 0 ? 0.14 : -0.14;
        [pelican addChildNode:PearlSCNCylinderBetween(SCNVector3Make(0.0, 0.18, z),
                                                      SCNVector3Make(0.0, -0.56, z), 0.045,
                                                      [UIColor colorWithRed:0.95 green:0.47 blue:0.10 alpha:1.0])];
        SCNNode *foot = PearlSCNBox(0.16, 0.04, 0.09, 0.01,
                                    [UIColor colorWithRed:0.95 green:0.47 blue:0.10 alpha:1.0]);
        foot.position = SCNVector3Make(0.02, -0.58, z);
        [pelican addChildNode:foot];
    }

    [pelican runAction:[SCNAction repeatActionForever:[SCNAction sequence:@[
        [SCNAction moveByX:0 y:0.035 z:0 duration:0.38],
        [SCNAction moveByX:0 y:-0.035 z:0 duration:0.38],
    ]]]];
}

@end
