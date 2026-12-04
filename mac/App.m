// DS-WiFi-Assistant window: runs the bundled ds-wifi-assistant tool with admin rights and shows its output.
// Plain AppKit, so it runs on OS X 10.9 Mavericks and later.
#import <Cocoa/Cocoa.h>

// Each argument goes through AppleScript's `quoted form of`, so names with spaces or quotes are safe.
static NSString *const kScript =
    @"on run argv\n"
     "  set cmd to \"\"\n"
     "  repeat with i from 2 to count of argv\n"
     "    set cmd to cmd & quoted form of (item i of argv) & \" \"\n"
     "  end repeat\n"
     "  do shell script cmd & \"> \" & quoted form of (item 1 of argv) & \" 2>&1\" with administrator privileges\n"
     "end run";
static NSString *const kYAWFC = @"95.217.72.119";

@interface AppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation AppDelegate {
  NSWindow *window;
  NSTextField *ssid, *dns;
  NSPopUpButton *channel;
  NSButton *button;
  NSTextView *log;
  NSTask *task;
  NSTimer *timer;
  NSString *dir, *heartbeat, *logFile;
}

static NSTextField *label(NSString *s, NSRect r) {
  NSTextField *t = [[NSTextField alloc] initWithFrame:r];
  t.stringValue = s;
  t.editable = t.selectable = t.bordered = t.drawsBackground = NO;
  return t;
}

- (void)applicationDidFinishLaunching:(NSNotification *)n {
  const CGFloat W = 400, H = 380;
  window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                       styleMask:NSTitledWindowMask | NSClosableWindowMask | NSMiniaturizableWindowMask
                                         backing:NSBackingStoreBuffered defer:NO];
  window.title = @"DS-WiFi-Assistant";
  NSView *v = window.contentView;
  NSUserDefaults *d = [NSUserDefaults standardUserDefaults];  // same keys as the earlier SwiftUI version
  [d registerDefaults:@{ @"ssid": @"DS-Online", @"channel": @6, @"dns": kYAWFC }];

  CGFloat y = H - 20;  // laid out top to bottom
  NSArray *names = @[ @"Network name", @"Channel", @"DNS server" ];
  for (NSUInteger i = 0; i < 3; i++) {
    y -= 26;
    NSTextField *l = label(names[i], NSMakeRect(20, y + 3, 110, 17));
    l.alignment = NSRightTextAlignment;
    [v addSubview:l];
  }
  ssid = [[NSTextField alloc] initWithFrame:NSMakeRect(140, H - 20 - 26, 240, 22)];
  ssid.stringValue = [d stringForKey:@"ssid"];
  channel = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(137, H - 20 - 52 - 2, 80, 26) pullsDown:NO];
  for (int c = 1; c <= 11; c++) [channel addItemWithTitle:[NSString stringWithFormat:@"%d", c]];
  [channel selectItemAtIndex:MAX(0, MIN(10, [d integerForKey:@"channel"] - 1))];
  dns = [[NSTextField alloc] initWithFrame:NSMakeRect(140, H - 20 - 78, 240, 22)];
  dns.stringValue = [d stringForKey:@"dns"];
  [dns.cell setPlaceholderString:kYAWFC];
  for (NSView *c in @[ ssid, channel, dns ]) [v addSubview:c];
  y -= 12 + 48;

  NSTextField *hint = label(@"Your Mac's internet must come from Ethernet or an iPhone over USB. "
                             "The network is open: anyone nearby can join while it's on.",
                            NSMakeRect(20, y, W - 40, 48));
  hint.font = [NSFont systemFontOfSize:12];
  hint.textColor = [NSColor respondsToSelector:@selector(secondaryLabelColor)]  // 10.10+
                       ? [NSColor performSelector:@selector(secondaryLabelColor)] : [NSColor grayColor];
  [hint.cell setWraps:YES];
  [v addSubview:hint];
  y -= 12 + 32;

  button = [[NSButton alloc] initWithFrame:NSMakeRect(20, y, W - 40, 32)];
  button.bezelStyle = NSRoundedBezelStyle;
  button.title = @"Start Hotspot";
  button.keyEquivalent = @"\r";
  button.target = self;
  button.action = @selector(toggle:);
  [v addSubview:button];
  y -= 12 + 150;

  NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(20, 20, W - 40, y - 20 + 150)];
  scroll.hasVerticalScroller = YES;
  scroll.borderType = NSBezelBorder;
  log = [[NSTextView alloc] initWithFrame:scroll.bounds];
  log.editable = NO;
  log.font = [NSFont userFixedPitchFontOfSize:11];
  log.string = @"Not running.";
  log.autoresizingMask = NSViewWidthSizable;
  scroll.documentView = log;
  [v addSubview:scroll];

  [window center];
  [window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { return YES; }
- (void)applicationWillTerminate:(NSNotification *)n { [self stop]; }

- (void)toggle:(id)sender {
  if (task) [self stop]; else [self start];
}

- (void)setRunning:(BOOL)running {
  button.title = running ? @"Stop Hotspot" : @"Start Hotspot";
  ssid.enabled = channel.enabled = dns.enabled = !running;
}

- (void)start {
  NSString *name = [ssid.stringValue stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
  NSString *server = [dns.stringValue stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
  long ch = channel.indexOfSelectedItem + 1;
  NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
  [d setObject:name forKey:@"ssid"];
  [d setInteger:ch forKey:@"channel"];
  [d setObject:server forKey:@"dns"];

  NSString *tool = [[NSBundle mainBundle] pathForResource:@"ds-wifi-assistant" ofType:nil];
  if (!tool) { log.string = @"The ds-wifi-assistant tool is missing from the app."; return; }
  NSFileManager *fm = [NSFileManager defaultManager];
  dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                   [NSString stringWithFormat:@"ds-wifi-assistant-%d", getpid()]];
  [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
  heartbeat = [dir stringByAppendingPathComponent:@"heartbeat"];
  logFile = [dir stringByAppendingPathComponent:@"log.txt"];
  [fm createFileAtPath:heartbeat contents:nil attributes:nil];
  [fm createFileAtPath:logFile contents:nil attributes:nil];

  NSMutableArray *args = [@[ @"-e", kScript, logFile, tool, @"--ssid", name, @"--channel",
                             [NSString stringWithFormat:@"%ld", ch], @"--heartbeat", heartbeat ] mutableCopy];
  if (server.length) [args addObjectsFromArray:@[ @"--dns", server ]];
  NSTask *t = [[NSTask alloc] init];
  t.launchPath = @"/usr/bin/osascript";
  t.arguments = args;
  NSPipe *errors = [NSPipe pipe];
  t.standardError = errors;
  __weak AppDelegate *me = self;
  t.terminationHandler = ^(NSTask *done) {
    NSData *e = [errors.fileHandleForReading readDataToEndOfFile];
    NSString *err = [[NSString alloc] initWithData:e encoding:NSUTF8StringEncoding] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{ [me finished:[err rangeOfString:@"-128"].location != NSNotFound]; });
  };
  @try {
    [t launch];
  } @catch (NSException *x) {
    log.string = [@"Couldn't start: " stringByAppendingString:x.reason ?: @"?"];
    return;
  }
  task = t;
  [self setRunning:YES];
  log.string = @"Waiting for your password...";
  timer = [NSTimer scheduledTimerWithTimeInterval:1 target:self selector:@selector(tick) userInfo:nil repeats:YES];
}

- (void)stop {
  if (heartbeat) [[NSFileManager defaultManager] removeItemAtPath:heartbeat error:NULL];  // the tool stops within 2 s
}

- (void)tick {
  if (!heartbeat) return;
  [[NSFileManager defaultManager] setAttributes:@{ NSFileModificationDate: [NSDate date] } ofItemAtPath:heartbeat error:NULL];
  NSString *text = [NSString stringWithContentsOfFile:logFile encoding:NSUTF8StringEncoding error:NULL];
  if (text.length && ![text isEqualToString:log.string]) {
    log.string = text;
    [log scrollRangeToVisible:NSMakeRange(text.length, 0)];
  }
}

- (void)finished:(BOOL)cancelled {
  [timer invalidate];
  timer = nil;
  [self tick];
  if (cancelled) log.string = @"Cancelled.";
  task = nil;
  [self setRunning:NO];
  [[NSFileManager defaultManager] removeItemAtPath:dir error:NULL];
  heartbeat = logFile = dir = nil;
}
@end

int main(int argc, const char **argv) {
  @autoreleasepool {
    NSApplication *app = [NSApplication sharedApplication];
    app.activationPolicy = NSApplicationActivationPolicyRegular;
    NSMenu *bar = [[NSMenu alloc] init], *appMenu = [[NSMenu alloc] init], *edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [appMenu addItemWithTitle:@"Quit DS-WiFi-Assistant" action:@selector(terminate:) keyEquivalent:@"q"];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    [[bar addItemWithTitle:@"" action:NULL keyEquivalent:@""] setSubmenu:appMenu];
    [[bar addItemWithTitle:@"Edit" action:NULL keyEquivalent:@""] setSubmenu:edit];
    app.mainMenu = bar;
    AppDelegate *delegate = [[AppDelegate alloc] init];
    app.delegate = delegate;
    [app run];
  }
  return 0;
}
