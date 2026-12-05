#import "Pelican2DScene.h"
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>

static SKShapeNode *PearlEllipse(CGFloat width, CGFloat height, UIColor *fill, UIColor *stroke, CGFloat lineWidth)
{
    UIBezierPath *path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(-width / 2, -height / 2, width, height)];
    SKShapeNode *node = [SKShapeNode shapeNodeWithPath:path.CGPath];
    node.fillColor = fill;
    node.strokeColor = stroke;
    node.lineWidth = lineWidth;
    node.antialiased = YES;
    return node;
}

static SKShapeNode *PearlLine(CGPoint a, CGPoint b, UIColor *color, CGFloat width)
{
    CGMutablePathRef path = CGPathCreateMutable();
    CGPathMoveToPoint(path, NULL, a.x, a.y);
    CGPathAddLineToPoint(path, NULL, b.x, b.y);
    SKShapeNode *node = [SKShapeNode shapeNodeWithPath:path];
    CGPathRelease(path);
    node.strokeColor = color;
    node.lineWidth = width;
    node.lineCap = kCGLineCapRound;
    node.fillColor = [UIColor clearColor];
    node.antialiased = YES;
    return node;
}

static SKShapeNode *PearlPath(CGMutablePathRef path, UIColor *fill, UIColor *stroke, CGFloat width)
{
    SKShapeNode *node = [SKShapeNode shapeNodeWithPath:path];
    node.fillColor = fill;
    node.strokeColor = stroke;
    node.lineWidth = width;
    node.lineJoin = kCGLineJoinRound;
    node.lineCap = kCGLineCapRound;
    node.antialiased = YES;
    return node;
}

@implementation Pelican2DScene {
    SKNode *_bike;
    SKNode *_rearWheel;
    SKNode *_frontWheel;
    SKNode *_crank;
    SKNode *_pelican;
    SKShapeNode *_leftLeg;
    SKShapeNode *_rightLeg;
    SKShapeNode *_leftFoot;
    SKShapeNode *_rightFoot;
    NSMutableArray<SKNode *> *_clouds;
    NSMutableArray<SKNode *> *_hills;
    NSMutableArray<SKNode *> *_stripes;
    SKNode *_stressNode;
    NSTimeInterval _lastTime;
    NSTimeInterval _fpsStart;
    unsigned long long _frames;
    double _fps;
    CGFloat _bikeBaseY;
    CGFloat _crankAngle;
    CGFloat _wheelAngle;
    CGFloat _stripePhase;
}

- (void)didMoveToView:(SKView *)view
{
    self.backgroundColor = [UIColor colorWithRed:0.42 green:0.70 blue:0.96 alpha:1.0];
    self.anchorPoint = CGPointZero;
    self.scaleMode = SKSceneScaleModeResizeFill;
    _clouds = [NSMutableArray array];
    _hills = [NSMutableArray array];
    _stripes = [NSMutableArray array];
    _lastTime = CACurrentMediaTime();
    _fpsStart = _lastTime;
    _frames = 0;
    _fps = 60.0;

    [self buildSky];
    [self buildBackground];
    [self buildBike];
    [self buildPelican];
    _bikeBaseY = self.size.height * 0.16 + 52.0;
    _bike.position = CGPointMake(self.size.width * 0.5, _bikeBaseY);
}

- (void)buildSky
{
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(8, 512)];
    UIImage *image = [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        CGContextRef c = context.CGContext;
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGFloat colors[] = {0.30, 0.62, 0.95, 1.0, 0.96, 0.84, 0.63, 1.0};
        CGFloat locations[] = {0.0, 1.0};
        CGGradientRef gradient = CGGradientCreateWithColorComponents(space, colors, locations, 2);
        CGContextDrawLinearGradient(c, gradient, CGPointMake(0, 0), CGPointMake(0, 512), 0);
        CGGradientRelease(gradient);
        CGColorSpaceRelease(space);
    }];
    SKSpriteNode *sky = [SKSpriteNode spriteNodeWithTexture:[SKTexture textureWithImage:image]];
    sky.size = self.size;
    sky.position = CGPointMake(self.size.width / 2, self.size.height / 2);
    sky.zPosition = -100;
    [self addChild:sky];

    SKShapeNode *sun = PearlEllipse(74, 74, [UIColor colorWithRed:1.0 green:0.91 blue:0.55 alpha:0.95],
                                    [UIColor colorWithRed:1.0 green:0.82 blue:0.25 alpha:1.0], 3);
    sun.position = CGPointMake(self.size.width * 0.80, self.size.height * 0.80);
    sun.zPosition = -95;
    [self addChild:sun];

    for (int i = 0; i < 4; i++) {
        SKNode *cloud = [SKNode node];
        SKShapeNode *a = PearlEllipse(76, 26, [UIColor colorWithWhite:1 alpha:0.92], [UIColor clearColor], 0);
        a.position = CGPointMake(-18, 0);
        [cloud addChild:a];
        SKShapeNode *b = PearlEllipse(52, 34, [UIColor colorWithWhite:1 alpha:0.92], [UIColor clearColor], 0);
        b.position = CGPointMake(14, 6);
        [cloud addChild:b];
        SKShapeNode *c = PearlEllipse(40, 22, [UIColor colorWithWhite:1 alpha:0.92], [UIColor clearColor], 0);
        c.position = CGPointMake(42, 0);
        [cloud addChild:c];
        cloud.position = CGPointMake(self.size.width * 0.02 + i * self.size.width * 0.28,
                                     self.size.height * 0.70 - i * self.size.height * 0.03);
        cloud.zPosition = -90;
        [self addChild:cloud];
        [_clouds addObject:cloud];
    }
}

- (void)buildBackground
{
    SKShapeNode *far = [SKShapeNode node];
    CGMutablePathRef farPath = CGPathCreateMutable();
    CGPathMoveToPoint(farPath, NULL, -self.size.width * 0.10, self.size.height * 0.16);
    CGPathAddCurveToPoint(farPath, NULL,
                          self.size.width * 0.10, self.size.height * 0.26,
                          self.size.width * 0.28, self.size.height * 0.22,
                          self.size.width * 0.45, self.size.height * 0.24);
    CGPathAddCurveToPoint(farPath, NULL,
                          self.size.width * 0.65, self.size.height * 0.26,
                          self.size.width * 0.85, self.size.height * 0.18,
                          self.size.width * 1.10, self.size.height * 0.20);
    CGPathAddLineToPoint(farPath, NULL, self.size.width * 1.10, 0);
    CGPathAddLineToPoint(farPath, NULL, -self.size.width * 0.10, 0);
    CGPathCloseSubpath(farPath);
    far.path = farPath;
    CGPathRelease(farPath);
    far.fillColor = [UIColor colorWithRed:0.38 green:0.62 blue:0.38 alpha:1.0];
    far.strokeColor = [UIColor clearColor];
    far.zPosition = -80;
    [self addChild:far];

    SKShapeNode *near = [SKShapeNode node];
    CGMutablePathRef nearPath = CGPathCreateMutable();
    CGPathMoveToPoint(nearPath, NULL, -self.size.width * 0.10, self.size.height * 0.10);
    CGPathAddCurveToPoint(nearPath, NULL,
                          self.size.width * 0.15, self.size.height * 0.18,
                          self.size.width * 0.32, self.size.height * 0.14,
                          self.size.width * 0.48, self.size.height * 0.12);
    CGPathAddCurveToPoint(nearPath, NULL,
                          self.size.width * 0.68, self.size.height * 0.10,
                          self.size.width * 0.86, self.size.height * 0.18,
                          self.size.width * 1.10, self.size.height * 0.10);
    CGPathAddLineToPoint(nearPath, NULL, self.size.width * 1.10, 0);
    CGPathAddLineToPoint(nearPath, NULL, -self.size.width * 0.10, 0);
    CGPathCloseSubpath(nearPath);
    near.path = nearPath;
    CGPathRelease(nearPath);
    near.fillColor = [UIColor colorWithRed:0.22 green:0.47 blue:0.30 alpha:1.0];
    near.strokeColor = [UIColor clearColor];
    near.zPosition = -75;
    [self addChild:near];

    SKSpriteNode *ground = [SKSpriteNode spriteNodeWithColor:[UIColor colorWithRed:0.16 green:0.20 blue:0.18 alpha:1.0]
                                                       size:CGSizeMake(self.size.width, self.size.height * 0.16)];
    ground.position = CGPointMake(self.size.width * 0.5, self.size.height * 0.08);
    ground.zPosition = -70;
    [self addChild:ground];

    SKSpriteNode *road = [SKSpriteNode spriteNodeWithColor:[UIColor colorWithWhite:0.23 alpha:1.0]
                                                     size:CGSizeMake(self.size.width, self.size.height * 0.05)];
    road.position = CGPointMake(self.size.width * 0.5, self.size.height * 0.135);
    road.zPosition = -65;
    [self addChild:road];

    for (int i = 0; i < 10; i++) {
        SKSpriteNode *stripe = [SKSpriteNode spriteNodeWithColor:[UIColor colorWithWhite:0.92 alpha:0.9]
                                                           size:CGSizeMake(46, 5)];
        stripe.position = CGPointMake(i * 60.0, self.size.height * 0.135);
        stripe.zPosition = -60;
        [self addChild:stripe];
        [_stripes addObject:stripe];
    }
}

- (void)buildBike
{
    _bike = [SKNode node];
    _bike.zPosition = 10;
    [self addChild:_bike];

    _rearWheel = [SKNode node];
    _rearWheel.position = CGPointMake(-78, 0);
    _rearWheel.zPosition = 1;
    [_bike addChild:_rearWheel];
    _frontWheel = [SKNode node];
    _frontWheel.position = CGPointMake(78, 0);
    _frontWheel.zPosition = 1;
    [_bike addChild:_frontWheel];

    for (SKNode *wheel in @[_rearWheel, _frontWheel]) {
        SKShapeNode *tire = PearlEllipse(104, 104, [UIColor clearColor], [UIColor colorWithWhite:0.10 alpha:1.0], 7);
        [wheel addChild:tire];
        SKShapeNode *rim = PearlEllipse(92, 92, [UIColor clearColor], [UIColor colorWithWhite:0.35 alpha:1.0], 1.5);
        [wheel addChild:rim];
        for (int i = 0; i < 8; i++) {
            CGFloat angle = i * M_PI / 4.0;
            SKShapeNode *spoke = PearlLine(CGPointZero,
                                           CGPointMake(cos(angle) * 45, sin(angle) * 45),
                                           [UIColor colorWithWhite:0.62 alpha:1.0], 1.7);
            [wheel addChild:spoke];
        }
        SKShapeNode *hub = PearlEllipse(12, 12, [UIColor colorWithWhite:0.85 alpha:1.0], [UIColor blackColor], 2);
        [wheel addChild:hub];
    }

    CGMutablePathRef frame = CGPathCreateMutable();
    CGPathMoveToPoint(frame, NULL, -78, 0);
    CGPathAddLineToPoint(frame, NULL, -12, 58);
    CGPathAddLineToPoint(frame, NULL, 0, 0);
    CGPathCloseSubpath(frame);
    CGPathMoveToPoint(frame, NULL, 0, 0);
    CGPathAddLineToPoint(frame, NULL, 78, 0);
    CGPathAddLineToPoint(frame, NULL, 62, 72);
    CGPathAddLineToPoint(frame, NULL, -12, 58);
    CGPathMoveToPoint(frame, NULL, 62, 72);
    CGPathAddLineToPoint(frame, NULL, 68, 88);
    CGPathMoveToPoint(frame, NULL, 58, 88);
    CGPathAddLineToPoint(frame, NULL, 78, 88);
    SKShapeNode *frameNode = PearlPath(frame, [UIColor clearColor],
                                       [UIColor colorWithRed:0.83 green:0.20 blue:0.19 alpha:1.0], 7);
    CGPathRelease(frame);
    frameNode.zPosition = 2;
    [_bike addChild:frameNode];

    SKShapeNode *seat = PearlEllipse(34, 10, [UIColor colorWithWhite:0.10 alpha:1.0], [UIColor blackColor], 1);
    seat.position = CGPointMake(-14, 62);
    seat.zRotation = 0.08;
    seat.zPosition = 3;
    [_bike addChild:seat];

    SKShapeNode *chainring = PearlEllipse(24, 24, [UIColor colorWithWhite:0.25 alpha:1.0],
                                          [UIColor colorWithWhite:0.65 alpha:1.0], 2);
    chainring.position = CGPointMake(0, 0);
    chainring.zPosition = 3;
    [_bike addChild:chainring];

    _crank = [SKNode node];
    _crank.position = CGPointMake(0, 0);
    _crank.zPosition = 4;
    [_bike addChild:_crank];
    SKShapeNode *armA = PearlLine(CGPointZero, CGPointMake(22, 0), [UIColor colorWithWhite:0.75 alpha:1.0], 5);
    SKShapeNode *armB = PearlLine(CGPointZero, CGPointMake(-22, 0), [UIColor colorWithWhite:0.75 alpha:1.0], 5);
    [_crank addChild:armA];
    [_crank addChild:armB];

    _leftFoot = PearlEllipse(18, 8, [UIColor colorWithRed:0.94 green:0.48 blue:0.12 alpha:1.0],
                             [UIColor clearColor], 0);
    _leftFoot.zPosition = 5;
    [_bike addChild:_leftFoot];
    _rightFoot = PearlEllipse(18, 8, [UIColor colorWithRed:0.94 green:0.48 blue:0.12 alpha:1.0],
                              [UIColor clearColor], 0);
    _rightFoot.zPosition = 5;
    [_bike addChild:_rightFoot];

    _leftLeg = [SKShapeNode node];
    _leftLeg.strokeColor = [UIColor colorWithRed:0.94 green:0.48 blue:0.12 alpha:1.0];
    _leftLeg.lineWidth = 9;
    _leftLeg.lineCap = kCGLineCapRound;
    _leftLeg.fillColor = [UIColor clearColor];
    _leftLeg.zPosition = 4;
    [_bike addChild:_leftLeg];
    _rightLeg = [SKShapeNode node];
    _rightLeg.strokeColor = [UIColor colorWithRed:0.94 green:0.48 blue:0.12 alpha:1.0];
    _rightLeg.lineWidth = 9;
    _rightLeg.lineCap = kCGLineCapRound;
    _rightLeg.fillColor = [UIColor clearColor];
    _rightLeg.zPosition = 4;
    [_bike addChild:_rightLeg];
}

- (void)buildPelican
{
    _pelican = [SKNode node];
    _pelican.position = CGPointMake(-2, 52);
    _pelican.zPosition = 6;
    [_bike addChild:_pelican];

    SKShapeNode *tail = [SKShapeNode node];
    CGMutablePathRef tailPath = CGPathCreateMutable();
    CGPathMoveToPoint(tailPath, NULL, -34, 26);
    CGPathAddLineToPoint(tailPath, NULL, -58, 42);
    CGPathAddLineToPoint(tailPath, NULL, -30, 42);
    CGPathCloseSubpath(tailPath);
    tail.path = tailPath;
    CGPathRelease(tailPath);
    tail.fillColor = [UIColor colorWithWhite:0.95 alpha:1.0];
    tail.strokeColor = [UIColor colorWithWhite:0.75 alpha:1.0];
    tail.lineWidth = 2;
    [_pelican addChild:tail];

    SKShapeNode *body = PearlEllipse(78, 56, [UIColor colorWithWhite:0.98 alpha:1.0],
                                     [UIColor colorWithWhite:0.72 alpha:1.0], 2);
    body.position = CGPointMake(0, 18);
    body.zRotation = -0.10;
    [_pelican addChild:body];

    CGMutablePathRef wingPath = CGPathCreateMutable();
    CGPathMoveToPoint(wingPath, NULL, -18, 28);
    CGPathAddCurveToPoint(wingPath, NULL, 8, 46, 48, 44, 62, 20);
    CGPathAddCurveToPoint(wingPath, NULL, 40, 10, 0, 8, -18, 28);
    CGPathCloseSubpath(wingPath);
    SKShapeNode *wing = PearlPath(wingPath, [UIColor colorWithWhite:0.88 alpha:1.0],
                                  [UIColor colorWithWhite:0.68 alpha:1.0], 1.5);
    CGPathRelease(wingPath);
    wing.position = CGPointMake(0, 28);
    wing.zRotation = -0.17;
    [_pelican addChild:wing];

    SKShapeNode *wingTip = PearlLine(CGPointMake(8, 38), CGPointMake(60, 66),
                                     [UIColor colorWithWhite:0.86 alpha:1.0], 11);
    wingTip.zPosition = -1;
    [_pelican addChild:wingTip];

    CGMutablePathRef neckPath = CGPathCreateMutable();
    CGPathMoveToPoint(neckPath, NULL, 12, 32);
    CGPathAddCurveToPoint(neckPath, NULL, 20, 58, 32, 68, 36, 86);
    SKShapeNode *neck = PearlPath(neckPath, [UIColor clearColor], [UIColor colorWithWhite:0.98 alpha:1.0], 17);
    CGPathRelease(neckPath);
    neck.lineCap = kCGLineCapRound;
    [_pelican addChild:neck];

    SKShapeNode *head = PearlEllipse(38, 34, [UIColor colorWithWhite:0.99 alpha:1.0],
                                     [UIColor colorWithWhite:0.75 alpha:1.0], 2);
    head.position = CGPointMake(38, 92);
    [_pelican addChild:head];

    CGMutablePathRef beakPath = CGPathCreateMutable();
    CGPathMoveToPoint(beakPath, NULL, 52, 96);
    CGPathAddLineToPoint(beakPath, NULL, 108, 88);
    CGPathAddLineToPoint(beakPath, NULL, 52, 78);
    CGPathCloseSubpath(beakPath);
    SKShapeNode *beak = PearlPath(beakPath, [UIColor colorWithRed:0.98 green:0.55 blue:0.12 alpha:1.0],
                                  [UIColor colorWithRed:0.78 green:0.34 blue:0.05 alpha:1.0], 2);
    CGPathRelease(beakPath);
    [_pelican addChild:beak];

    CGMutablePathRef pouchPath = CGPathCreateMutable();
    CGPathMoveToPoint(pouchPath, NULL, 54, 86);
    CGPathAddQuadCurveToPoint(pouchPath, NULL, 82, 78, 100, 85);
    CGPathAddQuadCurveToPoint(pouchPath, NULL, 82, 68, 54, 78);
    CGPathCloseSubpath(pouchPath);
    SKShapeNode *pouch = PearlPath(pouchPath, [UIColor colorWithRed:0.98 green:0.72 blue:0.38 alpha:0.9],
                                   [UIColor clearColor], 0);
    CGPathRelease(pouchPath);
    pouch.zPosition = -1;
    [_pelican addChild:pouch];

    SKShapeNode *eye = PearlEllipse(6, 6, [UIColor colorWithWhite:0.10 alpha:1.0], [UIColor clearColor], 0);
    eye.position = CGPointMake(44, 98);
    [_pelican addChild:eye];
    SKShapeNode *glint = PearlEllipse(2, 2, [UIColor whiteColor], [UIColor clearColor], 0);
    glint.position = CGPointMake(45.5, 99.5);
    [_pelican addChild:glint];

    SKShapeNode *crown = PearlLine(CGPointMake(28, 108), CGPointMake(34, 116),
                                   [UIColor colorWithRed:0.90 green:0.65 blue:0.10 alpha:1.0], 3);
    [_pelican addChild:crown];
}

- (void)setStress:(BOOL)enabled
{
    if (enabled) {
        if (_stressNode) return;
        _stressNode = [SKNode node];
        _stressNode.zPosition = 50;
        [self addChild:_stressNode];
        for (int i = 0; i < 240; i++) {
            CGFloat radius = 2 + arc4random_uniform(5);
            UIColor *color = [UIColor colorWithHue:(arc4random_uniform(360) / 360.0)
                                        saturation:0.85 brightness:0.95 alpha:0.85];
            SKShapeNode *dot = PearlEllipse(radius * 2, radius * 2, color, [UIColor clearColor], 0);
            dot.position = CGPointMake((CGFloat)(arc4random_uniform(1000)) / 1000.0 * self.size.width,
                                       (CGFloat)(arc4random_uniform(1000)) / 1000.0 * self.size.height);
            CGFloat duration = 2.5 + (arc4random_uniform(400) / 100.0);
            [dot runAction:[SKAction repeatActionForever:[SKAction sequence:@[
                [SKAction moveByX:-(self.size.width + 160) y:0 duration:duration],
                [SKAction moveByX:(self.size.width + 160) y:0 duration:0],
            ]]]];
            [_stressNode addChild:dot];
        }
    } else {
        [_stressNode removeFromParent];
        _stressNode = nil;
    }
}

- (void)update:(NSTimeInterval)currentTime
{
    double now = CACurrentMediaTime();
    double dt = now - _lastTime;
    _lastTime = now;
    if (dt <= 0 || dt > 0.2) dt = 1.0 / 60.0;

    _crankAngle += dt * 3.4;
    _wheelAngle += dt * 7.0;
    _crank.zRotation = _crankAngle;
    _rearWheel.zRotation = -_wheelAngle;
    _frontWheel.zRotation = -_wheelAngle;

    CGPoint hip = CGPointMake(-6, 58);
    CGFloat pedalRadius = 22;
    CGPoint pedalA = CGPointMake(cos(_crankAngle) * pedalRadius, sin(_crankAngle) * pedalRadius);
    CGPoint pedalB = CGPointMake(cos(_crankAngle + M_PI) * pedalRadius, sin(_crankAngle + M_PI) * pedalRadius);
    _leftFoot.position = pedalA;
    _rightFoot.position = pedalB;

    CGPoint midA = CGPointMake((hip.x + pedalA.x) / 2, (hip.y + pedalA.y) / 2);
    CGPoint midB = CGPointMake((hip.x + pedalB.x) / 2, (hip.y + pedalB.y) / 2);
    CGPoint dirA = CGPointMake(pedalA.x - hip.x, pedalA.y - hip.y);
    CGFloat lenA = MAX(1.0, sqrt(dirA.x * dirA.x + dirA.y * dirA.y));
    CGPoint kneeA = CGPointMake(midA.x - dirA.y / lenA * 10.0, midA.y + dirA.x / lenA * 10.0);
    CGPoint dirB = CGPointMake(pedalB.x - hip.x, pedalB.y - hip.y);
    CGFloat lenB = MAX(1.0, sqrt(dirB.x * dirB.x + dirB.y * dirB.y));
    CGPoint kneeB = CGPointMake(midB.x + dirB.y / lenB * 10.0, midB.y - dirB.x / lenB * 10.0);

    CGMutablePathRef legA = CGPathCreateMutable();
    CGPathMoveToPoint(legA, NULL, hip.x, hip.y);
    CGPathAddLineToPoint(legA, NULL, kneeA.x, kneeA.y);
    CGPathAddLineToPoint(legA, NULL, pedalA.x, pedalA.y);
    _leftLeg.path = legA;
    CGPathRelease(legA);
    CGMutablePathRef legB = CGPathCreateMutable();
    CGPathMoveToPoint(legB, NULL, hip.x, hip.y);
    CGPathAddLineToPoint(legB, NULL, kneeB.x, kneeB.y);
    CGPathAddLineToPoint(legB, NULL, pedalB.x, pedalB.y);
    _rightLeg.path = legB;
    CGPathRelease(legB);

    _bike.position = CGPointMake(self.size.width * 0.5, _bikeBaseY + sin(now * 6.5) * 2.0);
    _pelican.zRotation = sin(now * 3.2) * 0.025;

    for (SKNode *cloud in _clouds) {
        cloud.position = CGPointMake(cloud.position.x - dt * 7.0, cloud.position.y);
        if (cloud.position.x < -self.size.width * 0.20) {
            cloud.position = CGPointMake(self.size.width * 1.10, cloud.position.y);
        }
    }
    _stripePhase += dt * 210.0;
    if (_stripePhase > 60) _stripePhase -= 60;
    for (SKSpriteNode *stripe in _stripes) {
        CGFloat x = stripe.position.x - dt * 210.0;
        if (x < -60) x += 600;
        stripe.position = CGPointMake(x, stripe.position.y);
    }
    (void)_stripePhase;

    _frames++;
    if (now - _fpsStart >= 0.5) {
        _fps = (double)_frames / (now - _fpsStart);
        _frames = 0;
        _fpsStart = now;
    }
}

@end
