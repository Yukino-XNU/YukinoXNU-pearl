#import "BenchViewController.h"
#import "HUDView.h"
#import "PearlBenchmarks.h"

@implementation BenchViewController {
    HUDView *_hud;
    UITextView *_textView;
    UIButton *_runButton;
    UIActivityIndicatorView *_spinner;
    NSTimer *_hudTimer;
    BOOL _running;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.title = @"基准测试";
    self.view.backgroundColor = [UIColor blackColor];

    _hud = [[HUDView alloc] initWithFrame:CGRectZero];
    _hud.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_hud];

    _textView = [[UITextView alloc] initWithFrame:CGRectZero];
    _textView.translatesAutoresizingMaskIntoConstraints = NO;
    _textView.backgroundColor = [UIColor colorWithWhite:0.04 alpha:1.0];
    _textView.textColor = [UIColor colorWithRed:0.78 green:0.95 blue:0.80 alpha:1.0];
    _textView.font = [UIFont monospacedSystemFontOfSize:10.5 weight:UIFontWeightRegular];
    _textView.editable = NO;
    _textView.selectable = YES;
    _textView.alwaysBounceVertical = YES;
    _textView.layer.cornerRadius = 8;
    _textView.layer.masksToBounds = YES;
    _textView.textContainerInset = UIEdgeInsetsMake(8, 6, 8, 6);
    _textView.text = @"Pearl 性能测试\n\n点击“开始测试”运行 CPU / GPU / RAM / UFS 基准。\n2D 鹈鹕、3D 鹈鹕、3D 旋转木马页面会显示实时 FPS 和 HUD。\n";
    [self.view addSubview:_textView];

    _runButton = [UIButton buttonWithType:UIButtonTypeSystem];
    _runButton.translatesAutoresizingMaskIntoConstraints = NO;
    [_runButton setTitle:@"开始测试" forState:UIControlStateNormal];
    _runButton.titleLabel.font = [UIFont boldSystemFontOfSize:17];
    [_runButton setTitleColor:[UIColor blackColor] forState:UIControlStateNormal];
    _runButton.backgroundColor = [UIColor colorWithRed:0.45 green:0.95 blue:0.55 alpha:1.0];
    _runButton.layer.cornerRadius = 9;
    [_runButton addTarget:self action:@selector(runTests) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:_runButton];

    UIButton *clearButton = [UIButton buttonWithType:UIButtonTypeSystem];
    clearButton.translatesAutoresizingMaskIntoConstraints = NO;
    [clearButton setTitle:@"清空" forState:UIControlStateNormal];
    [clearButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    clearButton.backgroundColor = [UIColor colorWithWhite:0.18 alpha:1.0];
    clearButton.layer.cornerRadius = 9;
    [clearButton addTarget:self action:@selector(clearLog) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:clearButton];

    UIButton *copyButton = [UIButton buttonWithType:UIButtonTypeSystem];
    copyButton.translatesAutoresizingMaskIntoConstraints = NO;
    [copyButton setTitle:@"复制" forState:UIControlStateNormal];
    [copyButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    copyButton.backgroundColor = [UIColor colorWithWhite:0.18 alpha:1.0];
    copyButton.layer.cornerRadius = 9;
    [copyButton addTarget:self action:@selector(copyLog) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:copyButton];

    _spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
    _spinner.translatesAutoresizingMaskIntoConstraints = NO;
    _spinner.hidesWhenStopped = YES;
    [self.view addSubview:_spinner];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [_hud.topAnchor constraintEqualToAnchor:safe.topAnchor constant:8],
        [_hud.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_hud.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [_hud.heightAnchor constraintEqualToConstant:66],

        [_runButton.topAnchor constraintEqualToAnchor:_hud.bottomAnchor constant:10],
        [_runButton.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_runButton.heightAnchor constraintEqualToConstant:42],
        [_runButton.widthAnchor constraintEqualToConstant:132],

        [_spinner.centerYAnchor constraintEqualToAnchor:_runButton.centerYAnchor],
        [_spinner.leadingAnchor constraintEqualToAnchor:_runButton.trailingAnchor constant:12],

        [copyButton.topAnchor constraintEqualToAnchor:_runButton.topAnchor],
        [copyButton.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [copyButton.widthAnchor constraintEqualToConstant:58],
        [copyButton.heightAnchor constraintEqualToConstant:42],

        [clearButton.topAnchor constraintEqualToAnchor:_runButton.topAnchor],
        [clearButton.trailingAnchor constraintEqualToAnchor:copyButton.leadingAnchor constant:-8],
        [clearButton.widthAnchor constraintEqualToConstant:58],
        [clearButton.heightAnchor constraintEqualToConstant:42],

        [_textView.topAnchor constraintEqualToAnchor:_runButton.bottomAnchor constant:10],
        [_textView.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [_textView.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12],
        [_textView.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-10],
    ]];
}

- (void)viewDidAppear:(BOOL)animated
{
    [super viewDidAppear:animated];
    if (!_hudTimer) {
        _hudTimer = [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(tickHUD) userInfo:nil repeats:YES];
    }
}

- (void)viewWillDisappear:(BOOL)animated
{
    [super viewWillDisappear:animated];
    [_hudTimer invalidate];
    _hudTimer = nil;
}

- (void)tickHUD
{
    _hud.fps = 0;
    [_hud refresh];
}

- (void)appendLine:(NSString *)line
{
    if (!line) return;
    NSMutableString *text = [NSMutableString stringWithString:_textView.text ?: @""];
    [text appendString:line];
    [text appendString:@"\n"];
    if (text.length > 300000) [text deleteCharactersInRange:NSMakeRange(0, text.length - 200000)];
    _textView.text = text;
    NSRange end = NSMakeRange(_textView.text.length, 0);
    [_textView scrollRangeToVisible:end];
    [self writeLogLine:line];
}

- (void)writeLogLine:(NSString *)line
{
    NSString *path = @"/var/tmp/PearlBench.log";
    NSString *directory = [path stringByDeletingLastPathComponent];
    [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:NULL];
    if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
        [[NSFileManager defaultManager] createFileAtPath:path contents:[NSData data] attributes:nil];
    }
    NSFileHandle *handle = [NSFileHandle fileHandleForWritingAtPath:path];
    if (!handle) return;
    @try {
        [handle seekToEndOfFile];
        [handle writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]];
        [handle closeFile];
    } @catch (__unused NSException *exception) {}
}

- (void)runTests
{
    if (_running) return;
    _running = YES;
    _runButton.enabled = NO;
    _runButton.alpha = 0.5;
    [_spinner startAnimating];
    [self appendLine:@"\n================ 新一轮测试 ================"];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            [PearlBenchmarks runAllWithLog:^(NSString *line) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self appendLine:line];
                });
            }];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_running = NO;
            self->_runButton.enabled = YES;
            self->_runButton.alpha = 1.0;
            [self->_spinner stopAnimating];
            [self appendLine:@"（测试结束）"];
        });
    });
}

- (void)clearLog
{
    _textView.text = @"";
}

- (void)copyLog
{
    [UIPasteboard generalPasteboard].string = _textView.text ?: @"";
}

@end
