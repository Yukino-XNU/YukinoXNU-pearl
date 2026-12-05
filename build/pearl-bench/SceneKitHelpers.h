#import <SceneKit/SceneKit.h>
#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

SCNNode *PearlSCNNode(SCNGeometry *geometry, UIColor *color, SCNVector3 position);
SCNNode *PearlSCNSphere(CGFloat radius, UIColor *color);
SCNNode *PearlSCNBox(CGFloat width, CGFloat height, CGFloat length, CGFloat chamfer, UIColor *color);
SCNNode *PearlSCNCylinder(CGFloat radius, CGFloat height, UIColor *color);
SCNNode *PearlSCNCone(CGFloat topRadius, CGFloat bottomRadius, CGFloat height, UIColor *color);
SCNNode *PearlSCNTorus(CGFloat major, CGFloat minor, UIColor *color);
SCNNode *PearlSCNCylinderBetween(SCNVector3 a, SCNVector3 b, CGFloat radius, UIColor *color);
UIImage *PearlSCNGridImage(void);

NS_ASSUME_NONNULL_END
