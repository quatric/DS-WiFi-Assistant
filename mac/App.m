// DS-WiFi-Assistant window: runs the bundled ds-wifi-assistant tool with admin rights and shows its output.
// Plain AppKit, so it runs on OS X 10.9 Mavericks and later.
#import <Cocoa/Cocoa.h>
#include "crashreport.h"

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
static NSString *const kRepo = @"https://github.com/quatric/DS-WiFi-Assistant";

// Runs a tool and returns what it printed; *status gets its exit code (-1 if it couldn't start).
static NSString *runTool(NSString *path, NSArray *args, int *status) {
  NSTask *t = [[NSTask alloc] init];
  t.launchPath = path;
  t.arguments = args;
  NSPipe *out = [NSPipe pipe];
  t.standardOutput = out;
  t.standardError = [NSFileHandle fileHandleWithNullDevice];
  @try {
    [t launch];
  } @catch (NSException *x) {
    if (status) *status = -1;
    return @"";
  }
  NSData *d = [out.fileHandleForReading readDataToEndOfFile];
  [t waitUntilExit];
  if (status) *status = t.terminationStatus;
  return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: @"";
}

// The tag GitHub's /releases/latest redirected to. Only plain version tags pass, so it's safe in a URL.
static NSString *tagFromURL(NSString *url) {
  NSRange r = [url rangeOfString:@"/releases/tag/"];
  if (r.location == NSNotFound) return nil;
  NSString *tag = [url substringFromIndex:NSMaxRange(r)];
  NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"^v?[0-9]+(\\.[0-9]+)*$" options:0 error:NULL];
  return [re numberOfMatchesInString:tag options:0 range:NSMakeRange(0, tag.length)] ? tag : nil;
}

static BOOL isNewer(NSString *tag, NSString *mine) {
  if ([tag hasPrefix:@"v"]) tag = [tag substringFromIndex:1];
  return [tag compare:mine options:NSNumericSearch] == NSOrderedDescending;
}

// Waits for this app to quit, swaps in the new copy, starts it and cleans up. $1 pid, $2 new app, $3 this app, $4 staging.
static NSString *const kSwap =
    @"while kill -0 \"$1\" 2>/dev/null; do sleep 1; done\n"
     "mv \"$3\" \"$4/old.app\" && { mv \"$2\" \"$3\" || mv \"$4/old.app\" \"$3\"; }\n"
     "open \"$3\"; rm -rf \"$4\"";

// Downloads and unpacks the release next to this app and starts the swap. nil on success, else why not.
static NSString *installUpdate(NSString *tag) {
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *app = [[NSBundle mainBundle] bundlePath], *parent = app.stringByDeletingLastPathComponent;
  if (![fm isWritableFileAtPath:parent])  // also the case when macOS runs it from a read-only copy
    return [NSString stringWithFormat:@"DS-WiFi-Assistant can't write to %@.", parent];
  // staged beside the app so the final move stays on one disk
  NSString *tmpl = [parent stringByAppendingPathComponent:@".DS-WiFi-Assistant-update.XXXXXX"];
  char path[PATH_MAX];
  strlcpy(path, tmpl.fileSystemRepresentation, sizeof path);
  if (!mkdtemp(path)) return @"Couldn't make a folder for the download.";
  NSString *tmp = [fm stringWithFileSystemRepresentation:path length:strlen(path)];
  NSString *zip = [tmp stringByAppendingPathComponent:@"update.zip"];
  NSString *fresh = [tmp stringByAppendingPathComponent:@"new/DS-WiFi-Assistant.app"];
  NSString *url = [NSString stringWithFormat:@"%@/releases/download/%@/DS-WiFi-Assistant-macOS.zip", kRepo, tag];
  NSString *err = nil;
  int st;
  runTool(@"/usr/bin/curl", @[ @"-fsSL", @"-m", @"600", @"-o", zip, url ], &st);
  if (st) err = @"Couldn't download the update.";
  if (!err) {
    runTool(@"/usr/bin/ditto", @[ @"-x", @"-k", zip, [tmp stringByAppendingPathComponent:@"new"] ], &st);
    if (st || ![fm fileExistsAtPath:[fresh stringByAppendingPathComponent:@"Contents/MacOS/DS-WiFi-Assistant"]])
      err = @"The download didn't contain the app.";
  }
  if (!err) {
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = @"/usr/bin/nohup";
    t.arguments = @[ @"/bin/sh", @"-c", kSwap, @"sh", [NSString stringWithFormat:@"%d", getpid()], fresh, app, tmp ];
    t.standardOutput = t.standardError = [NSFileHandle fileHandleWithNullDevice];
    @try {
      [t launch];
    } @catch (NSException *x) {
      err = @"Couldn't start the update.";
    }
  }
  if (err) [fm removeItemAtPath:tmp error:NULL];
  return err;
}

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
  if (!getenv("DS_WIFI_ASSISTANT_NO_UPDATE_CHECK")) [self checkForUpdate];
}

- (void)checkForUpdate {
  NSString *mine = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    NSString *url = runTool(@"/usr/bin/curl", @[ @"-fsIL", @"-m", @"15", @"-o", @"/dev/null", @"-w", @"%{url_effective}",
                                                [kRepo stringByAppendingString:@"/releases/latest"] ], NULL);
    NSString *tag = tagFromURL(url);  // nil when offline: say nothing
    if (tag && mine && isNewer(tag, mine))
      dispatch_async(dispatch_get_main_queue(), ^{ [self offerUpdate:tag]; });
  });
}

- (void)offerUpdate:(NSString *)tag {
  if (task) {  // never interrupt a running hotspot; ask once it's off
    [self performSelector:@selector(offerUpdate:) withObject:tag afterDelay:5];
    return;
  }
  NSAlert *a = [[NSAlert alloc] init];
  a.messageText = @"Update available";
  a.informativeText = [NSString stringWithFormat:@"DS-WiFi-Assistant %@ is out (you have v%@).\n\n"
                                                  "Update now? The app restarts when it's done.", tag,
                       [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"]];
  [a addButtonWithTitle:@"Update Now"];
  [a addButtonWithTitle:@"Not Now"];
  if ([a runModal] != NSAlertFirstButtonReturn) return;
  button.enabled = NO;
  log.string = @"Downloading the update...";
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    NSString *err = installUpdate(tag);
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!err) { [NSApp terminate:nil]; return; }
      button.enabled = YES;
      log.string = @"Not running.";
      NSAlert *f = [[NSAlert alloc] init];
      f.messageText = @"Update failed";
      f.informativeText = [err stringByAppendingString:@"\n\nOpen the download page instead?"];
      [f addButtonWithTitle:@"Open Page"];
      [f addButtonWithTitle:@"Cancel"];
      if ([f runModal] == NSAlertFirstButtonReturn)
        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:[NSString stringWithFormat:@"%@/releases/tag/%@", kRepo, tag]]];
    });
  });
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
    if (argc > 1 && !strcmp(argv[1], "--selftest")) {
      NSString *base = [kRepo stringByAppendingString:@"/releases/tag/"];
      NSCAssert([tagFromURL([base stringByAppendingString:@"v1.2.0"]) isEqualToString:@"v1.2.0"], @"tag");
      for (NSString *bad in @[ @"v1;rm", @"nightly", @"" ])
        NSCAssert(!tagFromURL([base stringByAppendingString:bad]), @"bad tag %@", bad);
      NSCAssert(!tagFromURL(@"https://github.com/quatric/DS-WiFi-Assistant/releases"), @"no tag");
      NSCAssert(isNewer(@"v1.0.10", @"1.0.9") && !isNewer(@"v1.0.1", @"1.0.1") && !isNewer(@"v1.0", @"1.0.1"), @"order");
      puts("selftest ok");
      return 0;
    }
    crash_report_init();  // sends the note a crash left last time, and leaves one if this run crashes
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
