// DS-WiFi-Assistant for macOS: share a wired internet connection over an open Wi-Fi hotspot a Nintendo DS can join.
// macOS's hotspot code no longer accepts WEP, so this makes an open network.
//
//   sudo ./ds-wifi-assistant [--ssid NAME] [--channel 1-11] [--dns IP]     Ctrl+C stops and restores everything
//   ./ds-wifi-assistant --selftest
//
// Build: clang -fobjc-arc -arch arm64 -arch x86_64 -framework Foundation -framework CoreWLAN ds_wifi_assistant_mac.m -o ds-wifi-assistant
#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <objc/message.h>
#include <arpa/inet.h>
#include <signal.h>

static NSString *const kSubnet = @"192.168.77";
static NSString *const kBootpd = @"/etc/bootpd.plist";
static NSString *const kAnchor = @"com.apple/ds-wifi-assistant";
static NSString *const kCreator = @"ds-wifi-assistant";
// Default DNS is YAWFC (95.217.72.119), which points DS online games at working servers.
static const long kSecurityOpen = 0x2;  // CoreWiFi security bit; WEP bits (0x4, 0x8) are rejected by airportd's hotspot code
static const long kSecurityOpenOld = 0;  // the same "no security" in the older CWSecurity numbering
static volatile sig_atomic_t gStop = 0;

static NSString *sh(NSString *cmd) {
  FILE *f = popen(cmd.UTF8String, "r");
  if (!f) return @"";
  NSMutableData *d = [NSMutableData data];
  char buf[4096]; size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) [d appendBytes:buf length:n];
  pclose(f);
  return [[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]
      stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] ?: @"";
}

static BOOL isIPv4(NSString *s) { struct in_addr a; return inet_pton(AF_INET, s.UTF8String, &a) == 1; }

// --- bootpd config: add/remove only our own subnet so Internet Sharing's entries are left alone ---
static void bootpdAdd(NSMutableDictionary *cfg, NSString *iface, NSString *dns) {
  for (NSString *key in @[@"dhcp_enabled", @"detect_other_dhcp_server", @"ignore_allow_deny"]) {
    NSMutableArray *a = [cfg[key] isKindOfClass:NSArray.class] ? [cfg[key] mutableCopy] : [NSMutableArray array];
    if (![a containsObject:iface]) [a addObject:iface];
    cfg[key] = a;
  }
  NSMutableArray *subnets = [cfg[@"Subnets"] mutableCopy] ?: [NSMutableArray array];
  [subnets filterUsingPredicate:[NSPredicate predicateWithFormat:@"NOT (_creator == %@)", kCreator]];
  [subnets addObject:@{
    @"_creator": kCreator, @"allocate": @YES, @"interface": iface, @"name": [kSubnet stringByAppendingString:@"/24"],
    @"net_address": [kSubnet stringByAppendingString:@".0"], @"net_mask": @"255.255.255.0",
    @"net_range": @[[kSubnet stringByAppendingString:@".10"], [kSubnet stringByAppendingString:@".100"]],
    @"dhcp_router": [kSubnet stringByAppendingString:@".1"], @"dhcp_domain_name_server": @[dns],
    @"lease_min": @3600, @"lease_max": @3600,
  }];
  cfg[@"Subnets"] = subnets;
  if (!cfg[@"bootp_enabled"]) cfg[@"bootp_enabled"] = @NO;
}

static void bootpdRemove(NSMutableDictionary *cfg, NSString *iface) {
  NSMutableArray *subnets = [cfg[@"Subnets"] mutableCopy] ?: [NSMutableArray array];
  [subnets filterUsingPredicate:[NSPredicate predicateWithFormat:@"NOT (_creator == %@)", kCreator]];
  cfg[@"Subnets"] = subnets;
  BOOL stillUsed = [[subnets valueForKey:@"interface"] containsObject:iface];
  for (NSString *key in @[@"dhcp_enabled", @"detect_other_dhcp_server", @"ignore_allow_deny"])
    if (!stillUsed && [cfg[key] isKindOfClass:NSArray.class]) {
      NSMutableArray *a = [cfg[key] mutableCopy]; [a removeObject:iface]; cfg[key] = a;
    }
}

static BOOL bootpdHasOurs(NSDictionary *cfg) {
  return [[cfg[@"Subnets"] valueForKey:@"_creator"] containsObject:kCreator];
}

static NSMutableDictionary *bootpdRead(void) {
  NSData *d = [NSData dataWithContentsOfFile:kBootpd];
  id p = d ? [NSPropertyListSerialization propertyListWithData:d options:NSPropertyListMutableContainers format:NULL error:NULL] : nil;
  return [p isKindOfClass:NSDictionary.class] ? p : [NSMutableDictionary dictionary];
}

static void bootpdWrite(NSDictionary *cfg) {
  NSData *d = [NSPropertyListSerialization dataWithPropertyList:cfg format:NSPropertyListXMLFormat_v1_0 options:0 error:NULL];
  [d writeToFile:kBootpd atomically:YES];
  sh(@"pkill -HUP -x bootpd");  // a running bootpd rereads its config; otherwise launchd starts it with the new one
}

static int selftest(void) {
  NSMutableDictionary *cfg = [@{@"dhcp_enabled": @[@"bridge100"],
                                @"Subnets": @[@{@"_creator": @"com.apple.NetworkSharing", @"interface": @"bridge100"}]} mutableCopy];
  bootpdAdd(cfg, @"ap1", @"1.1.1.1");
  bootpdAdd(cfg, @"ap1", @"1.1.1.1");
  NSCAssert([cfg[@"Subnets"] count] == 2 && bootpdHasOurs(cfg), @"subnet added once");
  NSCAssert([cfg[@"dhcp_enabled"] isEqual:(@[@"bridge100", @"ap1"])], @"interface enabled once");
  bootpdRemove(cfg, @"ap1");
  NSCAssert([cfg[@"Subnets"] count] == 1 && !bootpdHasOurs(cfg), @"only our subnet removed");
  NSCAssert([cfg[@"dhcp_enabled"] isEqual:@[@"bridge100"]], @"Internet Sharing's interface kept");
  NSCAssert(isIPv4(@"192.168.1.1") && !isIPv4(@"1.2.3") && !isIPv4(@"x; rm -rf /"), @"IP check");
  printf("selftest ok\n");
  return 0;
}

static void onSignal(int sig) { (void)sig; gStop = 1; }

int main(int argc, char **argv) { @autoreleasepool {
  setvbuf(stdout, NULL, _IOLBF, 0);  // show status lines right away even when output goes to a file
  NSString *ssid = @"DS-Online", *dns = @"95.217.72.119", *heartbeat = nil; long channel = 6;
  for (int i = 1; i < argc; i++) {
    NSString *a = @(argv[i]), *v = i + 1 < argc ? @(argv[i + 1]) : nil;
    if ([a isEqual:@"--selftest"]) return selftest();
    else if ([a isEqual:@"--ssid"] && v) { ssid = v; i++; }
    else if ([a isEqual:@"--channel"] && v) { channel = v.integerValue; i++; }
    else if ([a isEqual:@"--dns"] && v) { dns = v; i++; }
    else if ([a isEqual:@"--heartbeat"] && v) { heartbeat = v; i++; }  // used by the app: run only while it keeps this file fresh
    else { fprintf(stderr, "usage: sudo %s [--ssid NAME] [--channel 1-11] [--dns IP]\n", argv[0]); return 2; }
  }
  NSData *ssidData = [ssid dataUsingEncoding:NSUTF8StringEncoding];
  if (ssidData.length < 1 || ssidData.length > 32) { fprintf(stderr, "Network name must be 1-32 characters.\n"); return 2; }
  if (channel < 1 || channel > 11) { fprintf(stderr, "Channel must be 1-11.\n"); return 2; }
  if (!isIPv4(dns)) { fprintf(stderr, "--dns must be an IPv4 address.\n"); return 2; }
  if (geteuid() != 0) { fprintf(stderr, "Please run with sudo.\n"); return 1; }

  Class client = NSClassFromString(@"CWWiFiClient");  // 10.10+; 10.9 has only +[CWInterface interface]
  CWInterface *wifi = client ? [[client sharedWiFiClient] interface]
                             : ((id(*)(id, SEL))objc_msgSend)([CWInterface class], NSSelectorFromString(@"interface"));
  NSString *upstream = sh(@"route -n get default 2>/dev/null | awk '/interface:/{print $2}'");
  if (!wifi) { fprintf(stderr, "No Wi-Fi hardware found.\n"); return 1; }
  if (!upstream.length || [upstream isEqual:wifi.interfaceName]) {
    fprintf(stderr, "Your Mac's internet has to come from Ethernet or an iPhone over USB, because the Wi-Fi\n"
                    "card will be busy running the hotspot. Plug one in and try again.\n");
    return 1;
  }
  CWChannel *ch = nil;
  for (CWChannel *c in wifi.supportedWLANChannels)
    if (c.channelNumber == channel && c.channelBand == kCWChannelBand2GHz) { ch = c; break; }
  if (!ch) { fprintf(stderr, "This Mac can't use channel %ld.\n", channel); return 1; }

  signal(SIGINT, onSignal); signal(SIGTERM, onSignal); signal(SIGHUP, onSignal);
  NSString *oldForwarding = sh(@"sysctl -n net.inet.ip.forwarding");
  NSString *apIface = nil, *pfToken = nil;

  SEL start = NSSelectorFromString(@"startHostAPModeWithSSID:securityType:channel:password:error:");
  if (![wifi respondsToSelector:start]) {
    fprintf(stderr, "This version of macOS doesn't have the hotspot feature this tool uses.\n");
    return 1;
  }
  NSError *err = nil;
  BOOL ok = ((BOOL(*)(id, SEL, id, long, id, id, NSError **))objc_msgSend)(wifi, start, ssidData, kSecurityOpen, ch, nil, &err);
  if (!ok) {  // older macOS numbers security types differently
    err = nil;
    ok = ((BOOL(*)(id, SEL, id, long, id, id, NSError **))objc_msgSend)(wifi, start, ssidData, kSecurityOpenOld, ch, nil, &err);
  }
  if (!ok) { fprintf(stderr, "macOS refused to start the hotspot: %s\n", err.localizedDescription.UTF8String); return 1; }

  // Apple Silicon Macs run the hotspot on a separate ap1 interface; older Macs use the Wi-Fi interface itself.
  for (int i = 0; i < 50 && !apIface; i++, usleep(100000))
    if ([sh(@"ifconfig ap1 2>/dev/null") rangeOfString:@"status: active"].location != NSNotFound) apIface = @"ap1";
  if (!apIface) apIface = wifi.interfaceName;

  sh([NSString stringWithFormat:@"ifconfig %@ inet %@.1 netmask 255.255.255.0 up", apIface, kSubnet]);
  NSMutableDictionary *cfg = bootpdRead();
  bootpdAdd(cfg, apIface, dns);
  bootpdWrite(cfg);
  sh(@"sysctl -w net.inet.ip.forwarding=1 >/dev/null");
  sh([NSString stringWithFormat:@"echo 'nat on %@ from %@.0/24 to any -> (%@)' | pfctl -a %@ -f - 2>/dev/null",
      upstream, kSubnet, upstream, kAnchor]);
  pfToken = sh(@"pfctl -E 2>&1 | awk '/Token/{print $NF}'");

  printf("\nHotspot \"%s\" is on (open network, channel %ld), sharing internet from %s.\n", ssid.UTF8String, channel, upstream.UTF8String);
  printf("On the DS: Nintendo WFC Settings > Connection > Search for an Access Point > %s\n", ssid.UTF8String);
  printf("Devices get DNS server %s. Press Ctrl+C to stop.\n\n", dns.UTF8String);

  NSUInteger (^leaseCount)(void) = ^NSUInteger {
    NSString *leases = [NSString stringWithContentsOfFile:@"/var/db/dhcpd_leases" encoding:NSUTF8StringEncoding error:NULL];
    return [leases ?: @"" componentsSeparatedByString:[NSString stringWithFormat:@"ip_address=%@.", kSubnet]].count - 1;
  };
  NSUInteger seen = leaseCount();  // leases from earlier runs stay in the file; only count new ones
  while (!gStop) {
    sleep(2);
    if (heartbeat) {
      NSDate *beat = [[NSFileManager.defaultManager attributesOfItemAtPath:heartbeat error:NULL] fileModificationDate];
      if (!beat || -beat.timeIntervalSinceNow > 10) break;  // app pressed Stop, quit or crashed
    }
    NSMutableDictionary *now = bootpdRead();
    if (!bootpdHasOurs(now)) { bootpdAdd(now, apIface, dns); bootpdWrite(now); }  // Internet Sharing rewrote the file
    NSUInteger count = leaseCount();
    if (count > seen) printf("A new device joined.\n");
    seen = MAX(seen, count);
  }

  printf("\nStopping and restoring network settings...\n");
  ((void(*)(id, SEL))objc_msgSend)(wifi, NSSelectorFromString(@"stopHostAPMode"));
  NSMutableDictionary *last = bootpdRead();
  bootpdRemove(last, apIface);
  bootpdWrite(last);
  sh([NSString stringWithFormat:@"pfctl -a %@ -F all 2>/dev/null", kAnchor]);
  if (pfToken.length) sh([NSString stringWithFormat:@"pfctl -X %@ 2>/dev/null", pfToken]);
  if (oldForwarding.length) sh([NSString stringWithFormat:@"sysctl -w net.inet.ip.forwarding=%@ >/dev/null", oldForwarding]);
  sh([NSString stringWithFormat:@"ifconfig %@ inet %@.1 delete 2>/dev/null", apIface, kSubnet]);
  printf("Done. Wi-Fi will reconnect on its own.\n");
  return 0;
}}
