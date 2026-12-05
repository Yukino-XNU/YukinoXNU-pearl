#import "SceneKitHelpers.h"
#include <math.h>

static SCNMaterial *PearlMaterial(UIColor *color)
{
    SCNMaterial *material = [SCNMaterial material];
    material.lightingModelName = SCNLightingModelBlinn;
    material.diffuse.contents = color;
    material.specular.contents = [UIColor colorWithWhite:0.25 alpha:1.0];
    material.shininess = 0.25;
    material.locksAmbientWithDiffuse = YES;
    return material;
}

SCNNode *PearlSCNNode(SCNGeometry *geometry, UIColor *color, SCNVector3 position)
{
    if (!geometry) return [SCNNode node];
    geometry.materials = @[PearlMaterial(color)];
    SCNNode *node = [SCNNode nodeWithGeometry:geometry];
    node.position = position;
    return node;
}

SCNNode *PearlSCNSphere(CGFloat radius, UIColor *color)
{
    return PearlSCNNode([SCNSphere sphereWithRadius:radius], color, SCNVector3Zero);
}

SCNNode *PearlSCNBox(CGFloat width, CGFloat height, CGFloat length, CGFloat chamfer, UIColor *color)
{
    SCNBox *box = [SCNBox boxWithWidth:width height:height length:length chamferRadius:chamfer];
    return PearlSCNNode(box, color, SCNVector3Zero);
}

SCNNode *PearlSCNCylinder(CGFloat radius, CGFloat height, UIColor *color)
{
    return PearlSCNNode([SCNCylinder cylinderWithRadius:radius height:height], color, SCNVector3Zero);
}

SCNNode *PearlSCNCone(CGFloat topRadius, CGFloat bottomRadius, CGFloat height, UIColor *color)
{
    return PearlSCNNode([SCNCone coneWithTopRadius:topRadius bottomRadius:bottomRadius height:height], color, SCNVector3Zero);
}

SCNNode *PearlSCNTorus(CGFloat major, CGFloat minor, UIColor *color)
{
    return PearlSCNNode([SCNTorus torusWithRingRadius:major pipeRadius:minor], color, SCNVector3Zero);
}

SCNNode *PearlSCNCylinderBetween(SCNVector3 a, SCNVector3 b, CGFloat radius, UIColor *color)
{
    CGFloat dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    CGFloat length = sqrt(dx * dx + dy * dy + dz * dz);
    if (length < 1e-5) return [SCNNode node];
    SCNNode *node = PearlSCNCylinder(radius, length, color);
    node.position = SCNVector3Make((a.x + b.x) / 2, (a.y + b.y) / 2, (a.z + b.z) / 2);

    SCNVector3 u = SCNVector3Make(dx / length, dy / length, dz / length);
    CGFloat dot = u.y; // dot((0,1,0), u)
    CGFloat ax = u.z, ay = 0, az = -u.x; // cross((0,1,0), u)
    CGFloat axisLength = sqrt(ax * ax + az * az);
    if (axisLength < 1e-5) {
        node.orientation = dot >= 0 ? SCNVector4Make(0, 0, 0, 1) : SCNVector4Make(1, 0, 0, 0);
        return node;
    }
    ax /= axisLength;
    az /= axisLength;
    CGFloat angle = acos(MAX(-1.0, MIN(1.0, dot)));
    CGFloat s = sin(angle / 2);
    node.orientation = SCNVector4Make(ax * s, ay * s, az * s, cos(angle / 2));
    return node;
}

UIImage *PearlSCNGridImage(void)
{
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(128, 128)];
    UIImage *image = [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        CGContextRef c = context.CGContext;
        CGContextSetFillColorWithColor(c, [UIColor colorWithWhite:0.08 alpha:1.0].CGColor);
        CGContextFillRect(c, CGRectMake(0, 0, 128, 128));
        CGContextSetStrokeColorWithColor(c, [UIColor colorWithRed:0.18 green:0.60 blue:0.72 alpha:0.65].CGColor);
        CGContextSetLineWidth(c, 1.5);
        for (int i = 0; i <= 128; i += 32) {
            CGContextMoveToPoint(c, 0, i);
            CGContextAddLineToPoint(c, 128, i);
            CGContextMoveToPoint(c, i, 0);
            CGContextAddLineToPoint(c, i, 128);
        }
        CGContextStrokePath(c);
    }];
    return image;
}
