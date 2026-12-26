// The system's back as AssistiveTouch's Back asks an app for it, for the tests that run on a simulator
// (ios_system_back_app.m, ios_nav_drive): what iOS 27.3's own does (AXPISystemActionHelper's performBack), step by step
// as its code reads, from a process beside the app's as the system's is. The simulator may be an older iOS, whose
// AssistiveTouch has no Back: the test's app runs itself once more for it, `--system-back`, caught before its main.
// Private calls, never in the host. For a simulator of the test's own: accessibility stays on in it afterwards.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static id sb_ask(id o, const char *name) {
  SEL s = sel_registerName(name);
  return o && [o respondsToSelector:s] ? ((id(*)(id, SEL))objc_msgSend)(o, s) : nil;
}
static NSDictionary *sb_said(id element) {
  if (!element) return @{};
  CGRect r = ((CGRect(*)(id, SEL))objc_msgSend)(element, sel_registerName("frame"));
  return @{
    @"label" : [sb_ask(element, "label") description] ?: @"",
    @"frame" : [NSString stringWithFormat:@"%g %g %g %g", r.origin.x, r.origin.y, r.size.width, r.size.height],
    @"responds" : @(((BOOL(*)(id, SEL))objc_msgSend)(element, sel_registerName("respondsToUserInteraction"))),
  };
}

// The app in front asked to go back, `times` in a row as a finger taps for it, `gap` ms between. `went`: how many
// something took, the rest nothing to go back from; `first` the element asked first, `asked` the last; of a single one,
// `all` there was to ask; of the last, `tries` how often one was looked for again (accessibility only just turned on),
// `ms` till one was found, and `apart` how long after the first it was asked.
static NSDictionary *sb_back(int times, double gap) {
  void *acc = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW);
  void *run = dlopen("/System/Library/PrivateFrameworks/AXRuntime.framework/AXRuntime", RTLD_NOW);
  int (*is_on)(void) = acc ? dlsym(acc, "_AXSApplicationAccessibilityEnabled") : NULL;
  void (*turn)(int) = acc ? dlsym(acc, "_AXSSetAccessibilityEnabled") : NULL;
  void (*turn_app)(int) = acc ? dlsym(acc, "_AXSApplicationAccessibilitySetEnabled") : NULL;
  unsigned long long *back_button = run ? dlsym(run, "kAXBackButtonTrait") : NULL;
  Class elements = NSClassFromString(@"AXElement");
  if (!is_on || !turn || !turn_app || !back_button || !elements) return @{@"error" : @"no AXRuntime here"};
  BOOL was_on = is_on() != 0;
  if (!was_on) {
    turn(1);
    turn_app(1);
  }
  NSMutableDictionary *said = [@{@"was_on" : @(was_on)} mutableCopy];
  CFAbsoluteTime first = 0;
  int went = 0;
  for (int i = 0; i < times; i++) {
    if (i) [NSThread sleepForTimeInterval:gap / 1000];
    CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
    id app = nil, asked = nil;
    int tries = 0;
    for (;; tries++) {
      app = ((id(*)(id, SEL, id))objc_msgSend)(elements, sel_registerName("defaultSystemShellFocusedApplicationWithOptions:"), nil);
      asked = sb_ask(app, "nativeFocusElement") ?: sb_ask(app, "firstElementInApplication");
      if (asked || was_on || i || tries == 15) break;
      [NSThread sleepForTimeInterval:0.1];
    }
    said[@"ms"] = @((int)((CFAbsoluteTimeGetCurrent() - began) * 1000));
    said[@"tries"] = @(tries);
    said[@"asked"] = sb_said(asked);
    if (!i) said[@"first"] = said[@"asked"];
    if (times == 1) {
      NSMutableArray *all = [NSMutableArray array];
      for (id e in (NSArray *)sb_ask(app, "explorerElements")) [all addObject:sb_said(e)];
      said[@"all"] = all;
    }
    if (!i) first = CFAbsoluteTimeGetCurrent();
    said[@"apart"] = @((int)((CFAbsoluteTimeGetCurrent() - first) * 1000));
    if (asked && ((BOOL(*)(id, SEL, int))objc_msgSend)(asked, sel_registerName("performAction:"), 2013)) {
      went++;
      continue;
    }
    for (id e in (NSArray *)sb_ask(app, "explorerElements")) {
      if (!((BOOL(*)(id, SEL, unsigned long long))objc_msgSend)(e, sel_registerName("hasAnyTraits:"), *back_button)) continue;
      went += ((BOOL(*)(id, SEL))objc_msgSend)(e, sel_registerName("press"));
      break;
    }
  }
  said[@"went"] = @(went);
  return said;
}

// The first element of the app in front with that label pressed, as a finger's tap on it does: `went` whether it was,
// `asked` that element, or `all` there were where it is not there.
static NSDictionary *sb_press(NSString *label) {
  dlopen("/System/Library/PrivateFrameworks/AXRuntime.framework/AXRuntime", RTLD_NOW);
  id app = ((id(*)(id, SEL, id))objc_msgSend)(NSClassFromString(@"AXElement"),
                                              sel_registerName("defaultSystemShellFocusedApplicationWithOptions:"), nil);
  NSMutableArray *all = [NSMutableArray array];
  for (id e in (NSArray *)sb_ask(app, "explorerElements")) {
    NSDictionary *it = sb_said(e);
    if ([it[@"label"] isEqual:label])
      return @{@"went" : @(((BOOL(*)(id, SEL))objc_msgSend)(e, sel_registerName("press"))), @"asked" : it};
    [all addObject:it];
  }
  return @{@"error" : [@"not there to press: " stringByAppendingString:label], @"all" : all};
}

// One of the system's own that reads an app out turned on or off ("VoiceOverTouch", "AssistiveTouchScanner": Switch
// Control's), as Settings turns it.
static NSDictionary *sb_turn(NSString *which, int on) {
  void *acc = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW);
  void (*set)(int) = acc ? dlsym(acc, [NSString stringWithFormat:@"_AXS%@SetEnabled", which].UTF8String) : NULL;
  int (*get)(void) = acc ? dlsym(acc, [NSString stringWithFormat:@"_AXS%@Enabled", which].UTF8String) : NULL;
  if (!set || !get) return @{@"error" : [@"no switch " stringByAppendingString:which]};
  // (read first: setting it to what this process last read, off before it read any, does nothing)
  if (get() != on) set(on);
  return @{@"on" : @(get())};
}

__attribute__((constructor)) static void sb_beside(void) {
  @autoreleasepool {
    NSArray<NSString *> *a = NSProcessInfo.processInfo.arguments;
    if (a.count < 2 || ![a[1] hasPrefix:@"--system-"]) return;
    NSDictionary *d = [a[1] isEqualToString:@"--system-press"]  ? sb_press(a[2])
                      : [a[1] isEqualToString:@"--system-turn"] ? sb_turn(a[2], a[3].intValue)
                                                                : sb_back(a.count > 2 ? a[2].intValue : 1, a.count > 3 ? a[3].doubleValue : 120);
    NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:NULL];
    fwrite(json.bytes, 1, json.length, stdout);
    fflush(stdout);
    _exit(0);
  }
}

// This app run again beside itself with `args`, `then` told on the main thread what it said (none of a run that failed).
static void sb_run(NSArray<NSString *> *args, void (^then)(NSDictionary *said)) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSString *me = NSBundle.mainBundle.executablePath;
    char *argv[8] = {(char *)me.fileSystemRepresentation};
    for (NSUInteger i = 0; i < args.count && i < 6; i++) argv[i + 1] = (char *)args[i].UTF8String;
    int out[2];
    pid_t child = 0;
    NSMutableData *said = [NSMutableData data];
    if (pipe(out) == 0) {
      posix_spawn_file_actions_t f;
      posix_spawn_file_actions_init(&f);
      posix_spawn_file_actions_adddup2(&f, out[1], 1);
      posix_spawn_file_actions_addclose(&f, out[0]);
      posix_spawn_file_actions_addclose(&f, out[1]);
      int failed = posix_spawn(&child, argv[0], &f, NULL, argv, environ);
      posix_spawn_file_actions_destroy(&f);
      close(out[1]);
      char b[4096];
      for (ssize_t n; !failed && (n = read(out[0], b, sizeof b)) > 0;) [said appendBytes:b length:(NSUInteger)n];
      close(out[0]);
      if (!failed) waitpid(child, NULL, 0);
    }
    NSDictionary *d = said.length ? [NSJSONSerialization JSONObjectWithData:said options:0 error:NULL] : nil;
    dispatch_async(dispatch_get_main_queue(), ^{ then(d ?: @{@"error" : @"nothing said"}); });
  });
}
