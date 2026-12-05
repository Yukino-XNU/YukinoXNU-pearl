#import "Pelican2DViewController.h"
#import "Pelican2DScene.h"
#import "HUDView.h"
#import <SpriteKit/SpriteKit.h>
#import <Metal/Metal.h>

@implementation Pelican2DViewController {
    SKView *_skView;
    Pelican2DScene *_scene;
    HUDView *_hud;
    UISwitch *_stressSwitch;
    NSTimer *_hudTimer;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.title = @"2D 鹈鹕";
    self.view.backgroundColor = [UIColor blackColor];
    if (MTLCreateSystemDefaultDevice() == nil) {
        UILabel *message = [[UILabel alloc] initWithFrame:CGRectZero];
        message.translatesAutoresizingMaskIntoConstraints = NO;
        message.text = @"Metal 设备不可用\n2D 动画需要 GPU 沙箱授权";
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

    _skView = [[SKView alloc] initWithFrame:self.view.bounds];
    _skView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _skView.showsFPS = YES;
    _skView.showsNodeCount = YES;
    _skView.showsDrawCount = YES;
    _skView.ignoresSiblingOrder = YES;
    _skView.preferredFramesPerSecond = 60;
    [self.view addSubview:_skView];

    _scene = [[Pelican2DScene alloc] initWithSize:self.view.bounds.size];
    _scene.scaleMode = SKSceneScaleModeResizeFill;
    [_skView presentScene:_scene];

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
    label.text = @"2D 压力模式（240 精灵）";
    label.textColor = [UIColor whiteColor];
    label.font = [UIFont systemFontOfSize:13 weight:UIFontWeightMedium];
    [bar addSubview:label];

    _stressSwitch = [[UISwitch alloc] initWithFrame:CGRectZero];
    _stressSwitch.translatesAutoresizingMaskIntoConstraints = NO;
    _stressSwitch.onTintColor = [UIColor colorWithRed:0.30 green:0.85 blue:0.50 alpha:1.0];
    [_stressSwitch addTarget:self action:@selector(stressChanged) forControlEvents:UIControlEventValueChanged];
    [bar addSubview:_stressSwitch];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [_hud.topAnchor constraintEqualToAnchor:safe.topAnchor constant:8],
        [_hud.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_hud.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [_hud.heightAnchor constraintEqualToConstant:66],

        [bar.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [bar.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [bar.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-8],
        [bar.heightAnchor constraintEqualToConstant:46],

        [label.leadingAnchor constraintEqualToAnchor:bar.leadingAnchor constant:12],
        [label.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],
        [_stressSwitch.trailingAnchor constraintEqualToAnchor:bar.trailingAnchor constant:-12],
        [_stressSwitch.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor],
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
    _hud.fps = _scene.fps;
    [_hud refresh];
}

- (void)stressChanged
{
    [_scene setStress:_stressSwitch.isOn];
}

@end
