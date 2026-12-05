#import "Carousel3DViewController.h"
#import "HUDView.h"
#import "SceneKitHelpers.h"
#import <SceneKit/SceneKit.h>
#import <Metal/Metal.h>

@interface Carousel3DViewController () <SCNSceneRendererDelegate>
@end

@implementation Carousel3DViewController {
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
    self.title = @"3D 旋转木马";
    self.view.backgroundColor = [UIColor blackColor];
    if (MTLCreateSystemDefaultDevice() == nil) {
        UILabel *message = [[UILabel alloc] initWithFrame:CGRectZero];
        message.translatesAutoresizingMaskIntoConstraints = NO;
        message.text = @"Metal 设备不可用\n3D 旋转木马需要 GPU 沙箱授权";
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
    _sceneView.backgroundColor = [UIColor colorWithRed:0.015 green:0.02 blue:0.04 alpha:1.0];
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
    label.text = @"3D 旋转木马 · 8 匹小马 + 中央大🐴 · 12 秒/圈 · 单指旋转";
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

- (SCNNode *)makeHorseWithBody:(UIColor *)bodyColor mane:(UIColor *)maneColor
{
    SCNNode *horse = [SCNNode node];

    SCNNode *body = PearlSCNSphere(0.40, bodyColor);
    body.scale = SCNVector3Make(1.55, 0.82, 0.70);
    [horse addChildNode:body];

    SCNNode *chest = PearlSCNSphere(0.30, bodyColor);
    chest.scale = SCNVector3Make(1.0, 0.95, 0.85);
    chest.position = SCNVector3Make(0.42, 0.02, 0);
    [horse addChildNode:chest];
    SCNNode *hind = PearlSCNSphere(0.32, bodyColor);
    hind.scale = SCNVector3Make(1.05, 1.0, 0.9);
    hind.position = SCNVector3Make(-0.42, 0.01, 0);
    [horse addChildNode:hind];

    [horse addChildNode:PearlSCNCylinderBetween(SCNVector3Make(0.46, 0.16, 0),
                                                SCNVector3Make(0.70, 0.66, 0), 0.135, bodyColor)];
    SCNNode *head = PearlSCNSphere(0.20, bodyColor);
    head.scale = SCNVector3Make(1.15, 0.82, 0.72);
    head.position = SCNVector3Make(0.75, 0.72, 0);
    [horse addChildNode:head];
    SCNNode *muzzle = PearlSCNBox(0.30, 0.18, 0.22, 0.05, bodyColor);
    muzzle.position = SCNVector3Make(1.00, 0.65, 0);
    [horse addChildNode:muzzle];
    SCNNode *nose = PearlSCNSphere(0.055, [UIColor colorWithWhite:0.20 alpha:1.0]);
    nose.scale = SCNVector3Make(1.2, 0.8, 1.2);
    nose.position = SCNVector3Make(1.15, 0.61, 0);
    [horse addChildNode:nose];

    for (int i = 0; i < 2; i++) {
        CGFloat z = i == 0 ? 0.075 : -0.075;
        SCNNode *ear = PearlSCNCone(0.01, 0.055, 0.18, bodyColor);
        ear.position = SCNVector3Make(0.68, 0.90, z);
        ear.eulerAngles = SCNVector3Make(0, 0, -0.15);
        [horse addChildNode:ear];
        SCNNode *eye = PearlSCNSphere(0.032, [UIColor colorWithWhite:0.04 alpha:1.0]);
        eye.position = SCNVector3Make(0.86, 0.77, z * 1.5);
        [horse addChildNode:eye];
    }

    for (int i = 0; i < 5; i++) {
        CGFloat t = i / 4.0;
        SCNNode *tuft = PearlSCNBox(0.09, 0.16, 0.05, 0.02, maneColor);
        tuft.position = SCNVector3Make(0.50 + t * 0.22, 0.44 + t * 0.40, 0.10);
        tuft.eulerAngles = SCNVector3Make(0, 0, -0.25);
        [horse addChildNode:tuft];
        SCNNode *tuft2 = [tuft clone];
        tuft2.position = SCNVector3Make(0.50 + t * 0.22, 0.44 + t * 0.40, -0.10);
        [horse addChildNode:tuft2];
    }

    SCNNode *tail = PearlSCNCone(0.06, 0.16, 0.55, maneColor);
    tail.eulerAngles = SCNVector3Make(0, 0, M_PI);
    tail.position = SCNVector3Make(-0.68, -0.12, 0);
    [horse addChildNode:tail];

    for (int i = 0; i < 4; i++) {
        CGFloat x = (i < 2) ? 0.38 : -0.38;
        CGFloat z = (i % 2 == 0) ? 0.19 : -0.19;
        [horse addChildNode:PearlSCNCylinderBetween(SCNVector3Make(x, -0.16, z),
                                                    SCNVector3Make(x, -0.78, z), 0.062, bodyColor)];
        SCNNode *hoof = PearlSCNBox(0.15, 0.10, 0.15, 0.02, [UIColor colorWithWhite:0.12 alpha:1.0]);
        hoof.position = SCNVector3Make(x, -0.80, z);
        [horse addChildNode:hoof];
    }

    return horse;
}

- (SCNNode *)poleWithHeight:(CGFloat)height radius:(CGFloat)radius color:(UIColor *)color
{
    SCNNode *pole = PearlSCNCylinder(radius, height, color);
    return pole;
}

- (void)buildScene
{
    SCNScene *scene = [SCNScene scene];
    scene.background.contents = [UIColor colorWithRed:0.015 green:0.02 blue:0.04 alpha:1.0];
    scene.fogStartDistance = 14.0;
    scene.fogEndDistance = 32.0;
    scene.fogColor = [UIColor colorWithRed:0.015 green:0.02 blue:0.04 alpha:1.0];

    SCNNode *cameraNode = [SCNNode node];
    SCNCamera *camera = [SCNCamera camera];
    camera.fieldOfView = 48;
    camera.zNear = 0.1;
    camera.zFar = 90;
    camera.wantsHDR = NO;
    cameraNode.camera = camera;
    cameraNode.position = SCNVector3Make(0, 5.2, 11.5);
    [cameraNode lookAt:SCNVector3Make(0, 2.1, 0) up:SCNVector3Make(0, 1, 0) localFront:SCNVector3Make(0, 0, -1)];
    [scene.rootNode addChildNode:cameraNode];

    SCNNode *ambient = [SCNNode node];
    ambient.light = [SCNLight light];
    ambient.light.type = SCNLightTypeAmbient;
    ambient.light.color = [UIColor colorWithWhite:0.32 alpha:1.0];
    ambient.light.intensity = 450;
    [scene.rootNode addChildNode:ambient];

    SCNNode *key = [SCNNode node];
    key.light = [SCNLight light];
    key.light.type = SCNLightTypeDirectional;
    key.light.color = [UIColor colorWithRed:1.0 green:0.93 blue:0.80 alpha:1.0];
    key.light.intensity = 1200;
    key.light.castsShadow = YES;
    key.light.shadowMode = SCNShadowModeForward;
    key.light.shadowMapSize = CGSizeMake(1024, 1024);
    key.light.shadowSampleCount = 8;
    key.light.shadowRadius = 5.0;
    key.light.orthographicScale = 12.0;
    key.position = SCNVector3Make(6, 12, 8);
    [key lookAt:SCNVector3Zero up:SCNVector3Make(0, 1, 0) localFront:SCNVector3Make(0, 0, -1)];
    [scene.rootNode addChildNode:key];

    SCNNode *spot = [SCNNode node];
    spot.light = [SCNLight light];
    spot.light.type = SCNLightTypeSpot;
    spot.light.color = [UIColor colorWithRed:1.0 green:0.78 blue:0.45 alpha:1.0];
    spot.light.intensity = 1800;
    spot.light.spotInnerAngle = 30;
    spot.light.spotOuterAngle = 70;
    spot.light.castsShadow = YES;
    spot.light.shadowMode = SCNShadowModeForward;
    spot.light.shadowMapSize = CGSizeMake(1024, 1024);
    spot.position = SCNVector3Make(0, 8.0, 3.0);
    [spot lookAt:SCNVector3Make(0, 1.2, 0) up:SCNVector3Make(0, 1, 0) localFront:SCNVector3Make(0, 0, -1)];
    [scene.rootNode addChildNode:spot];

    SCNFloor *floor = [SCNFloor floor];
    floor.reflectivity = 0;
    SCNMaterial *floorMaterial = [SCNMaterial material];
    floorMaterial.lightingModelName = SCNLightingModelBlinn;
    floorMaterial.diffuse.contents = PearlSCNGridImage();
    floorMaterial.diffuse.wrapS = SCNWrapModeRepeat;
    floorMaterial.diffuse.wrapT = SCNWrapModeRepeat;
    floorMaterial.diffuse.contentsTransform = SCNMatrix4MakeScale(18, 18, 1);
    floorMaterial.doubleSided = YES;
    floor.materials = @[floorMaterial];
    SCNNode *floorNode = [SCNNode nodeWithGeometry:floor];
    floorNode.position = SCNVector3Make(0, -0.01, 0);
    [scene.rootNode addChildNode:floorNode];

    SCNNode *carousel = [SCNNode node];
    [scene.rootNode addChildNode:carousel];

    SCNNode *platform = PearlSCNCylinder(3.5, 0.30, [UIColor colorWithRed:0.55 green:0.12 blue:0.16 alpha:1.0]);
    platform.position = SCNVector3Make(0, 0.15, 0);
    [carousel addChildNode:platform];
    SCNNode *platformRim = PearlSCNTorus(3.42, 0.07, [UIColor colorWithRed:0.95 green:0.70 blue:0.22 alpha:1.0]);
    platformRim.position = SCNVector3Make(0, 0.31, 0);
    platformRim.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [carousel addChildNode:platformRim];

    SCNNode *pole = [self poleWithHeight:4.7 radius:0.14 color:[UIColor colorWithRed:0.95 green:0.72 blue:0.25 alpha:1.0]];
    pole.position = SCNVector3Make(0, 2.35, 0);
    [carousel addChildNode:pole];

    SCNNode *canopy = PearlSCNCone(0.12, 3.8, 1.0, [UIColor colorWithRed:0.72 green:0.10 blue:0.16 alpha:1.0]);
    canopy.position = SCNVector3Make(0, 4.75, 0);
    [carousel addChildNode:canopy];
    SCNNode *canopyRim = PearlSCNTorus(3.62, 0.08, [UIColor colorWithRed:1.0 green:0.78 blue:0.28 alpha:1.0]);
    canopyRim.position = SCNVector3Make(0, 4.28, 0);
    canopyRim.eulerAngles = SCNVector3Make(M_PI_2, 0, 0);
    [carousel addChildNode:canopyRim];

    for (int i = 0; i < 16; i++) {
        CGFloat angle = i * 2.0 * M_PI / 16.0;
        SCNNode *lamp = PearlSCNSphere(0.075, [UIColor colorWithRed:1.0 green:0.86 blue:0.45 alpha:1.0]);
        lamp.position = SCNVector3Make(cos(angle) * 3.45, 4.24, sin(angle) * 3.45);
        SCNMaterial *material = lamp.geometry.firstMaterial;
        material.emission.contents = [UIColor colorWithRed:1.0 green:0.75 blue:0.25 alpha:1.0];
        material.lightingModelName = SCNLightingModelConstant;
        [carousel addChildNode:lamp];
    }

    // The big central horse.
    SCNNode *centerPedestal = PearlSCNCylinder(0.75, 0.22, [UIColor colorWithRed:0.30 green:0.10 blue:0.12 alpha:1.0]);
    centerPedestal.position = SCNVector3Make(0, 0.36, 0);
    [carousel addChildNode:centerPedestal];
    SCNNode *bigHorse = [self makeHorseWithBody:[UIColor colorWithRed:0.98 green:0.82 blue:0.42 alpha:1.0]
                                          mane:[UIColor colorWithRed:0.42 green:0.20 blue:0.08 alpha:1.0]];
    bigHorse.scale = SCNVector3Make(1.55, 1.55, 1.55);
    bigHorse.position = SCNVector3Make(0, 1.45, 0);
    bigHorse.eulerAngles = SCNVector3Make(0, -M_PI_2, 0);
    [carousel addChildNode:bigHorse];
    [bigHorse runAction:[SCNAction repeatActionForever:[SCNAction sequence:@[
        [SCNAction moveByX:0 y:0.10 z:0 duration:0.55],
        [SCNAction moveByX:0 y:-0.10 z:0 duration:0.55],
    ]]]];

    NSArray<UIColor *> *bodyColors = @[
        [UIColor colorWithRed:0.97 green:0.95 blue:0.88 alpha:1.0],
        [UIColor colorWithRed:0.86 green:0.55 blue:0.68 alpha:1.0],
        [UIColor colorWithRed:0.58 green:0.76 blue:0.95 alpha:1.0],
        [UIColor colorWithRed:0.95 green:0.76 blue:0.42 alpha:1.0],
    ];
    for (int i = 0; i < 8; i++) {
        CGFloat angle = i * 2.0 * M_PI / 8.0;
        CGFloat radius = 2.45;
        SCNVector3 position = SCNVector3Make(cos(angle) * radius, 1.15, sin(angle) * radius);

        SCNNode *horse = [self makeHorseWithBody:bodyColors[i % bodyColors.count]
                                           mane:[UIColor colorWithRed:0.30 green:0.16 blue:0.08 alpha:1.0]];
        horse.scale = SCNVector3Make(0.82, 0.82, 0.82);
        horse.position = position;
        horse.eulerAngles = SCNVector3Make(0, -angle + M_PI_2, 0);
        [carousel addChildNode:horse];

        SCNNode *horsePole = PearlSCNCylinder(0.045, 3.2,
                                              [UIColor colorWithRed:0.95 green:0.72 blue:0.28 alpha:1.0]);
        horsePole.position = SCNVector3Make(position.x, 2.55, position.z);
        [carousel addChildNode:horsePole];

        CGFloat phase = (CGFloat)i * 0.14;
        [horse runAction:[SCNAction repeatActionForever:[SCNAction sequence:@[
            [SCNAction waitForDuration:phase],
            [SCNAction moveByX:0 y:0.16 z:0 duration:0.55],
            [SCNAction moveByX:0 y:-0.16 z:0 duration:0.55],
            [SCNAction waitForDuration:MAX(0.0, 0.8 - phase)],
        ]]]];
    }

    [carousel runAction:[SCNAction repeatActionForever:[SCNAction rotateByAngle:2.0 * M_PI
                                                              aroundAxis:SCNVector3Make(0, 1, 0)
                                                                duration:12.0]]];

    _sceneView.scene = scene;
}

@end
