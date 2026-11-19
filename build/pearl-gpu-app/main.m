#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include "pearl-test-common.h"
unsigned pearl_test_mode=0;
static NSArray<UIButton *> *testButtons;
static UITextView *testLog;
static UIImageView *renderedImage;
static UILabel *statusLabel;
static int resultLog=-1;
static NSMutableString *pendingLog;
static BOOL logFlushScheduled,presentationScheduled;
static UIImage *pendingImage;
static void flush_log_view(void){
 if(pendingLog.length){[testLog.textStorage appendAttributedString:[[NSAttributedString alloc]initWithString:pendingLog]];[pendingLog setString:@""];[testLog scrollRangeToVisible:NSMakeRange(testLog.text.length,0)];}
 logFlushScheduled=NO;
}
static void app_log(const char *line){
 @autoreleasepool{
 if(resultLog>=0)dprintf(resultLog,"%s\n",line);
 NSString *text=[[NSString alloc] initWithUTF8String:line];
 if(!text)return;
 dispatch_async(dispatch_get_main_queue(),^{if(!pendingLog)pendingLog=[NSMutableString new];[pendingLog appendFormat:@"%@\n",text];if(!logFlushScheduled){logFlushScheduled=YES;dispatch_after(dispatch_time(DISPATCH_TIME_NOW,200*NSEC_PER_MSEC),dispatch_get_main_queue(),^{flush_log_view();});}});
 }
}
void pearl_gpu_present(const void *pixels,unsigned width,unsigned height){
 if(!pixels||!width||!height||width>1080||height>820)return;
 /* The worker's outer pool spans the complete test. Drain temporary image
  * objects per frame; pendingImage/the image view retain the visible data. */
 @autoreleasepool{
 NSData *data=[NSData dataWithBytes:pixels length:(NSUInteger)width*height*4];
 CGDataProviderRef provider=CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
 CGColorSpaceRef colors=CGColorSpaceCreateDeviceRGB();
 CGImageRef image=CGImageCreate(width,height,8,32,width*4,colors,kCGBitmapByteOrder32Big|kCGImageAlphaPremultipliedLast,provider,NULL,false,kCGRenderingIntentDefault);
 UIImage *output=image?[UIImage imageWithCGImage:image]:nil;
 if(image)CGImageRelease(image);CGColorSpaceRelease(colors);CGDataProviderRelease(provider);
 @synchronized(renderedImage){pendingImage=output;if(presentationScheduled)return;presentationScheduled=YES;}
 dispatch_async(dispatch_get_main_queue(),^{UIImage *latest;@synchronized(renderedImage){latest=pendingImage;pendingImage=nil;presentationScheduled=NO;}renderedImage.image=latest;});
 }
}
@interface PearlController:UIViewController
@end
@implementation PearlController
-(void)viewDidLoad{
 [super viewDidLoad];self.view.backgroundColor=UIColor.systemBackgroundColor;
 UILabel *title=[UILabel new];title.text=@"Pearl GPU 测试";title.font=[UIFont boldSystemFontOfSize:26];
 statusLabel=[UILabel new];statusLabel.text=@"选择一项 GPU 测试";statusLabel.numberOfLines=0;
 NSMutableArray<UIButton *> *buttons=[NSMutableArray new];
 for(unsigned i=0;i<3;++i){UIButton *button=[UIButton buttonWithType:UIButtonTypeSystem];button.tag=i;[button setTitle:@[@"计算与内存读回",@"2D 清屏与三角形",@"3D 旋转三角锥"][i] forState:UIControlStateNormal];button.titleLabel.font=[UIFont boldSystemFontOfSize:19];[button addTarget:self action:@selector(runTest:) forControlEvents:UIControlEventTouchUpInside];[buttons addObject:button];}
 testButtons=buttons;
 renderedImage=[UIImageView new];renderedImage.contentMode=UIViewContentModeScaleAspectFit;renderedImage.backgroundColor=UIColor.secondarySystemBackgroundColor;renderedImage.layer.magnificationFilter=kCAFilterNearest;
 UILabel *note=[UILabel new];note.text=@"上方显示 GPU 实际读回图像。每次打开可选一项，退出后重开再测。3D 测试逐帧校验读回图像，显示速度包含读回与校验耗时。";note.font=[UIFont systemFontOfSize:13];note.numberOfLines=0;
 testLog=[UITextView new];testLog.editable=NO;testLog.font=[UIFont monospacedSystemFontOfSize:10 weight:UIFontWeightRegular];testLog.backgroundColor=UIColor.secondarySystemBackgroundColor;
 UIStackView *stack=[[UIStackView alloc]initWithArrangedSubviews:@[title,statusLabel,buttons[0],buttons[1],buttons[2],renderedImage,note,testLog]];stack.axis=UILayoutConstraintAxisVertical;stack.spacing=6;stack.translatesAutoresizingMaskIntoConstraints=NO;[self.view addSubview:stack];
 UILayoutGuide *safe=self.view.safeAreaLayoutGuide;
 [NSLayoutConstraint activateConstraints:@[[stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],[stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],[stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],[stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-12],[renderedImage.heightAnchor constraintEqualToConstant:UIScreen.mainScreen.bounds.size.height/3.0],[testLog.heightAnchor constraintGreaterThanOrEqualToConstant:80]]];
 pearl_test_log=app_log;console=open("/dev/console",O_WRONLY|O_NOFOLLOW);
 NSString *directory=[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs"];
 [[NSFileManager defaultManager]createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:NULL];
 resultLog=open([[directory stringByAppendingPathComponent:@"PearlGPU.log"]fileSystemRepresentation],O_WRONLY|O_CREAT|O_APPEND|O_NOFOLLOW,0644);
 say("Pearl GPU app opened pid=%d log=%s",getpid(),[directory fileSystemRepresentation]);
}
-(void)runTest:(UIButton *)button{
 unsigned mode=(unsigned)button.tag;pearl_test_mode=mode;
 for(UIButton *item in testButtons)item.enabled=NO;
 statusLabel.text=@"正在运行，请保持 App 在前台…";
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
  @autoreleasepool{
   alarm(240);int rc=125;
   if(!prepare_memory_limit()){
    io_service_t service=IOServiceGetMatchingService(MACH_PORT_NULL,IOServiceMatching("MaliService"));
    if(service){IOObjectRelease(service);rc=vk_test();}else{say("Pearl GPU app: MaliService unavailable");rc=124;}
   }
   alarm(0);say("Pearl GPU app mode=%u result=%d",mode,rc);if(resultLog>=0)fsync(resultLog);
   dispatch_async(dispatch_get_main_queue(),^{flush_log_view();statusLabel.text=rc==0?(@[@"计算、导入与2D校验通过",@"2D 清屏与三角形校验通过",@"3D 旋转三角锥：20 秒校验通过"][mode]):[NSString stringWithFormat:@"未通过，错误码 %d；详见下方日志",rc];});
  }
 });
}
@end
@interface PearlDelegate:UIResponder<UIApplicationDelegate>
@property(nonatomic,strong)UIWindow *window;
@end
@implementation PearlDelegate
-(BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options{
 (void)application;(void)options;self.window=[[UIWindow alloc]initWithFrame:UIScreen.mainScreen.bounds];self.window.rootViewController=[PearlController new];[self.window makeKeyAndVisible];return YES;
}
@end
int main(int argc,char **argv){@autoreleasepool{return UIApplicationMain(argc,argv,nil,NSStringFromClass(PearlDelegate.class));}}
