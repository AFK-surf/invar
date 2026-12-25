// A partition's cookies, read and set with or without a view open (apple_web.h).
#pragma once

static BOOL cookie_str_has_ctl(NSString *s) {
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c < 0x20 || c == 0x7f) return YES;
  }
  return NO;
}

static const double kBrowserCookieMaxExpires = 253402300799.0;

int32_t mb_host_browser_set_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  BOOL eff_persistent = (persistent != 0) && partition.length > 0 && !browser_being_deleted(partition);
  NSString *json = mb_ns_from_string(json_s) ?: @"";
  NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![parsed isKindOfClass:NSArray.class]) return 0;
  NSArray *items = (NSArray *)parsed;
  NSMutableArray<NSHTTPCookie *> *built = [NSMutableArray arrayWithCapacity:items.count];
  for (id raw in items) {
    if (![raw isKindOfClass:NSDictionary.class]) return 0;
    NSDictionary *d = (NSDictionary *)raw;
    id name_v = d[@"name"], val_v = d[@"value"], dom_v = d[@"domain"], path_v = d[@"path"];
    if (![name_v isKindOfClass:NSString.class] || ![val_v isKindOfClass:NSString.class] ||
        ![dom_v isKindOfClass:NSString.class])
      return 0;
    NSString *name = (NSString *)name_v;
    NSString *val = (NSString *)val_v;
    NSString *dom = (NSString *)dom_v;
    NSString *path = [path_v isKindOfClass:NSString.class] && ((NSString *)path_v).length ? (NSString *)path_v : @"/";
    if (!name.length || !dom.length || ![path hasPrefix:@"/"]) return 0;
    if (cookie_str_has_ctl(name) || cookie_str_has_ctl(val) || cookie_str_has_ctl(dom) || cookie_str_has_ctl(path))
      return 0;
    BOOL secure = [d[@"secure"] isKindOfClass:NSNumber.class] ? [d[@"secure"] boolValue] : NO;
    BOOL httpOnly = [d[@"httpOnly"] isKindOfClass:NSNumber.class] ? [d[@"httpOnly"] boolValue] : NO;
    NSMutableDictionary<NSHTTPCookiePropertyKey, id> *props = [NSMutableDictionary dictionary];
    props[NSHTTPCookieName] = name;
    props[NSHTTPCookieValue] = val;
    props[NSHTTPCookieDomain] = dom;
    props[NSHTTPCookiePath] = path;
    if (secure) props[NSHTTPCookieSecure] = @"TRUE";
    if (httpOnly) props[@"HttpOnly"] = @"TRUE";
    id exp_v = d[@"expires"];
    if ([exp_v isKindOfClass:NSNumber.class]) {
      double exp = [(NSNumber *)exp_v doubleValue];
      if (!isfinite(exp) || exp > kBrowserCookieMaxExpires) return 0;
      if (exp > 0.0) props[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:exp];
    }
    id ss_v = d[@"sameSite"];
    if (ss_v) {
      if (![ss_v isKindOfClass:NSString.class] || !((NSString *)ss_v).length) return 0;
      NSString *ss = [(NSString *)ss_v lowercaseString];
      if (@available(macOS 10.15, iOS 13.0, *)) {
        if ([ss isEqualToString:@"lax"]) {
          props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
        } else if ([ss isEqualToString:@"strict"]) {
          props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteStrict;
        } else if ([ss isEqualToString:@"none"]) {
          if (!secure) return 0;
          props[NSHTTPCookieSameSitePolicy] = @"None";
        } else {
          return 0;
        }
      }
    } else if (@available(macOS 10.15, iOS 13.0, *)) {
      props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
    }
    NSHTTPCookie *c = [NSHTTPCookie cookieWithProperties:props];
    if (!c) return 0;
    [built addObject:c];
  }
  WKWebsiteDataStore *store = browser_store(partition, eff_persistent);
  if (!store) return 0;
  WKHTTPCookieStore *cs = store.httpCookieStore;
  for (NSHTTPCookie *c in built) {
    [cs setCookie:c completionHandler:nil];
  }
  return 1;
}

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

static int32_t apple_cookie_next_req = 1;

static int32_t apple_cookie_alloc_req(void) {
  int32_t id = apple_cookie_next_req;
  apple_cookie_next_req = (apple_cookie_next_req >= INT32_MAX || apple_cookie_next_req <= 0) ? 1 : (apple_cookie_next_req + 1);
  return id;
}

typedef void (^AppleCookieOpBlock)(dispatch_block_t done);
static NSMutableDictionary<NSString *, NSMutableArray<AppleCookieOpBlock> *> *apple_cookie_queues;

static void apple_cookie_pump_queue(NSString *qkey) {
  NSMutableArray<AppleCookieOpBlock> *q = apple_cookie_queues[qkey];
  if (!q || q.count == 0) {
    [apple_cookie_queues removeObjectForKey:qkey];
    return;
  }
  AppleCookieOpBlock head = q[0];
  __block BOOL finished = NO;
  dispatch_block_t done = ^{
    dispatch_block_t advance = ^{
      if (finished) return;
      finished = YES;
      NSMutableArray<AppleCookieOpBlock> *cur = apple_cookie_queues[qkey];
      if (cur && cur.count > 0) [cur removeObjectAtIndex:0];
      apple_cookie_pump_queue(qkey);
    };
    if ([NSThread isMainThread]) advance();
    else dispatch_async(dispatch_get_main_queue(), advance);
  };
  head(done);
}

static void apple_cookie_enqueue(NSString *partition, BOOL want_persistent, AppleCookieOpBlock op) {
  if (!apple_cookie_queues) apple_cookie_queues = [NSMutableDictionary new];
  NSString *qkey = [NSString stringWithFormat:@"%@:%@", want_persistent ? @"p" : @"e", partition ?: @""];
  NSMutableArray<AppleCookieOpBlock> *q = apple_cookie_queues[qkey];
  if (!q) {
    q = [NSMutableArray array];
    apple_cookie_queues[qkey] = q;
  }
  [q addObject:[op copy]];
  if (q.count == 1) {
    dispatch_async(dispatch_get_main_queue(), ^{
      apple_cookie_pump_queue(qkey);
    });
  }
}

static NSString *apple_cookie_ascii_lower(NSString *s) {
  if (!s.length) return @"";
  NSMutableString *out = [NSMutableString stringWithCapacity:s.length];
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c >= 'A' && c <= 'Z') c = (unichar)(c + 32);
    [out appendFormat:@"%C", c];
  }
  return out;
}

// A partitioned cookie's (CHIPS) partition key: the site at the top of the page, which WebKit gives and takes among a
// cookie's properties. Nil for one in none, and where the system's WebKit has no partitioned cookies.
static NSString *const kAppleCookiePartition = @"StoragePartition";

static NSString *apple_cookie_partition(NSHTTPCookie *c) {
  id site = c.properties[kAppleCookiePartition];
  return [site isKindOfClass:NSString.class] && [site length] ? site : nil;
}

// The partition key asked in `d`, nil for none (whether a page of another site was between, WebKit does not tell).
static NSString *apple_cookie_asked_partition(NSDictionary *d) {
  id key = d[@"partitionKey"];
  if (![key isKindOfClass:NSDictionary.class]) return nil;
  id site = key[@"site"];
  return [site isKindOfClass:NSString.class] ? site : @"";
}

static NSString *apple_cookie_slot_key(NSString *domain, NSString *path, NSString *name, NSString *partition) {
  return [NSString stringWithFormat:@"%@\n%@\n%@%@", apple_cookie_ascii_lower(domain), path.length ? path : @"/",
                                    name ?: @"", partition ? [@"\n" stringByAppendingString:partition] : @""];
}

static NSString *apple_cookie_key_of(NSHTTPCookie *c) {
  return apple_cookie_slot_key(c.domain, c.path, c.name, apple_cookie_partition(c));
}

// `o`, a cookie told, with its partition key where it has one.
static NSDictionary *apple_cookie_with_partition(NSDictionary *o, NSHTTPCookie *c) {
  NSString *site = apple_cookie_partition(c);
  if (!site) return o;
  NSMutableDictionary *m = [o mutableCopy];
  m[@"partitionKey"] = @{@"site" : site, @"cross" : @NO};
  return m;
}

static void apple_cookie_post_json(NSDictionary *payload) {
  NSData *d = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
  if (d) mb_post("system", (const char *)d.bytes, d.length, NULL, 0);
}

static void apple_cookie_post_get_err(int32_t req_id, NSString *err) {
  apple_cookie_post_json(@{
    @"browser_cookies_get" : @{
      @"id" : @(req_id),
      @"ok" : @NO,
      @"error" : err ?: @"cookie query failed",
      @"cookies" : @[],
    }
  });
}

static void apple_cookie_post_set_result(int32_t req_id, BOOL ok, NSString *err, int32_t written,
                                         int32_t skipped, int32_t failed, NSArray *items) {
  apple_cookie_post_json(@{
    @"browser_cookies_set" : @{
      @"id" : @(req_id),
      @"ok" : ok ? @YES : @NO,
      @"error" : err ?: @"",
      @"written" : @(written),
      @"skipped" : @(skipped),
      @"failed" : @(failed),
      @"items" : items ?: @[],
    }
  });
}

static NSString *apple_cookie_same_site_str(NSHTTPCookie *c) {
  if (@available(macOS 10.15, iOS 13.0, *)) {
    NSHTTPCookieStringPolicy pol = c.sameSitePolicy;
    if (!pol || !pol.length) return @"unspecified";
    if ([pol isEqualToString:NSHTTPCookieSameSiteStrict]) return @"strict";
    if ([pol isEqualToString:NSHTTPCookieSameSiteLax]) return @"lax";
    if ([pol caseInsensitiveCompare:@"none"] == NSOrderedSame) return @"none";
  }
  return @"unspecified";
}

static NSHTTPCookie *apple_cookie_from_dict(NSDictionary *d, NSString **err_out) {
  id name_v = d[@"name"], val_v = d[@"value"], dom_v = d[@"domain"], path_v = d[@"path"];
  if (![name_v isKindOfClass:NSString.class] || ![val_v isKindOfClass:NSString.class] ||
      ![dom_v isKindOfClass:NSString.class]) {
    if (err_out) *err_out = @"invalid cookie fields";
    return nil;
  }
  NSString *name = (NSString *)name_v;
  NSString *val = (NSString *)val_v;
  NSString *raw_dom = (NSString *)dom_v;
  NSString *dom = raw_dom;
  id ho_v = d[@"hostOnly"];
  if (ho_v) {
    if (![ho_v isKindOfClass:NSNumber.class] || (ho_v != (id)kCFBooleanTrue && ho_v != (id)kCFBooleanFalse)) {
      if (err_out) *err_out = @"invalid cookie hostOnly";
      return nil;
    }
    BOOL ho = [ho_v boolValue];
    if (ho && [dom hasPrefix:@"."]) {
      if (err_out) *err_out = @"hostOnly conflicts with leading dot in domain";
      return nil;
    }
    if (!ho && ![dom hasPrefix:@"."]) {
      dom = [@"." stringByAppendingString:dom];
    }
  }
  NSString *path = [path_v isKindOfClass:NSString.class] && ((NSString *)path_v).length ? (NSString *)path_v : @"/";
  if (!name.length || !dom.length || ![path hasPrefix:@"/"]) {
    if (err_out) *err_out = @"invalid cookie name/domain/path";
    return nil;
  }
  if (cookie_str_has_ctl(name) || cookie_str_has_ctl(val) || cookie_str_has_ctl(dom) || cookie_str_has_ctl(path)) {
    if (err_out) *err_out = @"cookie contains control characters";
    return nil;
  }
  BOOL secure = [d[@"secure"] isKindOfClass:NSNumber.class] ? [d[@"secure"] boolValue] : NO;
  BOOL httpOnly = [d[@"httpOnly"] isKindOfClass:NSNumber.class] ? [d[@"httpOnly"] boolValue] : NO;
  // RFC 6265bis §4.1.3.1 cookie name prefixes (ASCII case-insensitive).
  NSString *lower_name = apple_cookie_ascii_lower(name);
  if ([lower_name hasPrefix:@"__secure-"]) {
    if (!secure) {
      if (err_out) *err_out = @"__Secure- cookie requires Secure";
      return nil;
    }
  } else if ([lower_name hasPrefix:@"__host-"]) {
    BOOL host_only = ![raw_dom hasPrefix:@"."] && ![dom hasPrefix:@"."];
    if (!secure || !host_only || ![path isEqualToString:@"/"]) {
      if (err_out) *err_out = @"__Host- cookie requires Secure, host-only domain, and Path=/";
      return nil;
    }
  }
  NSMutableDictionary<NSHTTPCookiePropertyKey, id> *props = [NSMutableDictionary dictionary];
  props[NSHTTPCookieName] = name;
  props[NSHTTPCookieValue] = val;
  props[NSHTTPCookieDomain] = dom;
  props[NSHTTPCookiePath] = path;
  if (secure) props[NSHTTPCookieSecure] = @"TRUE";
  if (httpOnly) props[@"HttpOnly"] = @"TRUE";
  id exp_v = d[@"expires"];
  if ([exp_v isKindOfClass:NSNumber.class]) {
    double exp = [(NSNumber *)exp_v doubleValue];
    if (!isfinite(exp) || exp > kBrowserCookieMaxExpires) {
      if (err_out) *err_out = @"invalid cookie expires";
      return nil;
    }
    if (exp > 0.0) props[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:exp];
  }
  id ss_v = d[@"sameSite"];
  if (ss_v) {
    if (![ss_v isKindOfClass:NSString.class] || !((NSString *)ss_v).length) {
      if (err_out) *err_out = @"invalid cookie sameSite";
      return nil;
    }
    NSString *ss = apple_cookie_ascii_lower((NSString *)ss_v);
    if (@available(macOS 10.15, iOS 13.0, *)) {
      if ([ss isEqualToString:@"lax"]) {
        props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
      } else if ([ss isEqualToString:@"strict"]) {
        props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteStrict;
      } else if ([ss isEqualToString:@"none"]) {
        if (!secure) {
          if (err_out) *err_out = @"SameSite=None requires Secure";
          return nil;
        }
        props[NSHTTPCookieSameSitePolicy] = @"None";
      } else if ([ss isEqualToString:@"unspecified"]) {
        // Leave NSHTTPCookieSameSitePolicy unset so round-trips stay unspecified.
      } else {
        if (err_out) *err_out = @"invalid cookie sameSite";
        return nil;
      }
    } else if ([ss isEqualToString:@"none"] && !secure) {
      if (err_out) *err_out = @"SameSite=None requires Secure";
      return nil;
    } else if (![ss isEqualToString:@"lax"] && ![ss isEqualToString:@"strict"] && ![ss isEqualToString:@"none"] &&
               ![ss isEqualToString:@"unspecified"]) {
      if (err_out) *err_out = @"invalid cookie sameSite";
      return nil;
    }
  } else if (@available(macOS 10.15, iOS 13.0, *)) {
    props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
  }
  NSString *partition = apple_cookie_asked_partition(d);
  if (partition) props[kAppleCookiePartition] = partition;
  NSHTTPCookie *c = [NSHTTPCookie cookieWithProperties:props];
  if (!c && err_out) *err_out = @"NSHTTPCookie rejected properties";
  if (c && partition && ![apple_cookie_partition(c) isEqualToString:partition]) {
    // (never written as one of no partition key)
    if (err_out) *err_out = @"no partition key taken by this system's WebKit";
    return nil;
  }
  return c;
}

static WKWebsiteDataStore *apple_cookie_open_store(NSString *partition, BOOL want_persistent, NSString **err_out) {
  BOOL eff_persistent = want_persistent && partition.length > 0;
  if (eff_persistent) {
    if (browser_being_deleted(partition)) {
      if (err_out) *err_out = @"persistent partition is being deleted";
      return nil;
    }
    if (@available(macOS 14.0, iOS 17.0, *)) {
      WKWebsiteDataStore *store = browser_store(partition, YES);
      if (!store || !store.isPersistent) {
        if (err_out) *err_out = @"persistent cookie store unavailable";
        return nil;
      }
      return store;
    }
    if (err_out) *err_out = @"persistent partitioned cookie store requires macOS 14 / iOS 17";
    return nil;
  }
  WKWebsiteDataStore *store = browser_store(partition, NO);
  if (!store && err_out) *err_out = @"cookie store unavailable";
  return store;
}

static BOOL apple_cookie_parse_url(NSString *url, BOOL *is_https_out, NSString **host_out, NSString **path_out) {
  if (!browser_addr_ok(url)) return NO;
  NSURL *u = [NSURL URLWithString:url];
  NSURL *std = u ? u.standardizedURL : nil;
  NSString *stdStr = std ? std.absoluteString : url;
  const char *su = stdStr.UTF8String;
  if (!su) return NO;
  char host_buf[512];
  if (!mb_url_host(su, host_buf, sizeof host_buf)) return NO;
  BOOL is_https = (strncasecmp(su, "https://", 8) == 0);
  NSURLComponents *sc = std ? [NSURLComponents componentsWithURL:std resolvingAgainstBaseURL:NO] : nil;
  NSString *path = sc.percentEncodedPath.length ? sc.percentEncodedPath : @"/";
  if (is_https_out) *is_https_out = is_https;
  if (host_out) *host_out = [NSString stringWithUTF8String:host_buf];
  if (path_out) *path_out = path;
  return YES;
}

static BOOL apple_cookie_matches_url(NSHTTPCookie *c, BOOL is_https, NSString *req_host, NSString *req_path,
                                     double now_sec) {
  if (!c || !req_host.length || !req_path.length) return NO;
  if (c.expiresDate && c.expiresDate.timeIntervalSince1970 <= now_sec) return NO;
  if (c.isSecure && !is_https) return NO;
  NSString *raw_dom = c.domain ?: @"";
  if (!raw_dom.length) return NO;
  BOOL is_domain_cookie = [raw_dom hasPrefix:@"."];
  NSString *dom_part = is_domain_cookie ? [raw_dom substringFromIndex:1] : raw_dom;
  const char *dp = dom_part.UTF8String;
  const char *rh = req_host.UTF8String;
  if (!dp || !rh) return NO;
  char dom_buf[512];
  if (!mb_host_canon(dp, strlen(dp), dom_buf, sizeof dom_buf)) return NO;
  BOOL dom_ok = NO;
  if (strcmp(rh, dom_buf) == 0) {
    dom_ok = YES;
  } else if (is_domain_cookie && !mb_host_is_ip(rh) && !mb_host_is_ip(dom_buf)) {
    NSString *suffix = [@"." stringByAppendingString:[NSString stringWithUTF8String:dom_buf]];
    dom_ok = [req_host hasSuffix:suffix];
  }
  if (!dom_ok) return NO;
  NSString *cp = c.path.length ? c.path : @"/";
  if ([req_path isEqualToString:cp]) return YES;
  if (![req_path hasPrefix:cp]) return NO;
  return [cp hasSuffix:@"/"] || (req_path.length > cp.length && [req_path characterAtIndex:cp.length] == '/');
}

static void apple_cookie_post_for_url_err(int32_t req_id, NSString *err) {
  apple_cookie_post_json(@{
    @"browser_cookies_for_url" : @{
      @"id" : @(req_id),
      @"ok" : @NO,
      @"error" : err ?: @"cookie query failed",
      @"cookies" : @[],
    }
  });
}

static void apple_cookie_post_for_url_ok(int32_t req_id, NSArray *cookies) {
  apple_cookie_post_json(@{
    @"browser_cookies_for_url" : @{
      @"id" : @(req_id),
      @"ok" : @YES,
      @"error" : @"",
      @"cookies" : cookies ?: @[],
    }
  });
}

// Every cookie `store` has. A persistent store nothing has used in this process yet answers "none" to getAllCookies: on
// macOS 15 and 26, whatever its file has and however often it is asked (27 does not). It answers right once it was asked
// something else, so it is asked that first: its cookie policy, or before macOS 14 its records of cookies.
static void apple_cookies_all(WKWebsiteDataStore *store, void (^then)(NSArray<NSHTTPCookie *> *cookies)) {
  dispatch_block_t all = ^{ [store.httpCookieStore getAllCookies:then]; };
  if (!store.isPersistent) {
    all();
  } else if (@available(macOS 14.0, iOS 17.0, *)) {
    [store.httpCookieStore getCookiePolicy:^(WKCookiePolicy policy) {
      (void)policy;
      all();
    }];
  } else {
    [store fetchDataRecordsOfTypes:[NSSet setWithObject:WKWebsiteDataTypeCookies]
                 completionHandler:^(NSArray<WKWebsiteDataRecord *> *records) {
                   (void)records;
                   all();
                 }];
  }
}

static void apple_cookie_read_store_async(NSString *partition, BOOL want_persistent, NSUInteger drop_gen,
                                          dispatch_block_t done, void (^on_store)(WKWebsiteDataStore *),
                                          dispatch_block_t on_empty, void (^on_err)(NSString *)) {
  if (browser_drop_gen_of(partition) != drop_gen) {
    on_err(@"partition dropped");
    done();
    return;
  }
  if (want_persistent && browser_being_deleted(partition)) {
    on_err(@"persistent partition is being deleted");
    done();
    return;
  }
  if (!want_persistent) {
    WKWebsiteDataStore *cached = browser_stores[browser_store_key(partition, NO)];
    if (!cached) {
      on_empty();
      done();
      return;
    }
    on_store(cached);
    return;
  }
  if (@available(macOS 14.0, iOS 17.0, *)) {
    WKWebsiteDataStore *cached = browser_stores[browser_store_key(partition, YES)];
    if (cached && cached.isPersistent) {
      on_store(cached);
      return;
    }
    NSUUID *want_id = browser_store_id(partition);
    [WKWebsiteDataStore fetchAllDataStoreIdentifiers:^(NSArray<NSUUID *> *ids) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (browser_drop_gen_of(partition) != drop_gen || browser_being_deleted(partition)) {
          on_err(@"partition dropped");
          done();
          return;
        }
        if (![ids containsObject:want_id]) {
          on_empty();
          done();
          return;
        }
        NSString *open_err = nil;
        WKWebsiteDataStore *store = apple_cookie_open_store(partition, YES, &open_err);
        if (!store) {
          on_err(open_err);
          done();
          return;
        }
        on_store(store);
      });
    }];
    return;
  }
  on_err(@"persistent partitioned cookie store requires macOS 14 / iOS 17");
  done();
}

int32_t mb_host_browser_get_cookies(moonbit_string_t part_s, int32_t persistent) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);
  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    apple_cookie_read_store_async(
        partition, want_persistent, drop_gen, done,
        ^(WKWebsiteDataStore *store) {
          apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *cookies) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
                apple_cookie_post_get_err(req_id, @"partition dropped");
                done();
                return;
              }
              NSMutableArray *out = [NSMutableArray arrayWithCapacity:cookies.count];
              for (NSHTTPCookie *c in cookies) {
                NSString *dom = c.domain ?: @"";
                NSString *path = c.path.length ? c.path : @"/";
                double exp = c.expiresDate ? c.expiresDate.timeIntervalSince1970 : 0.0;
                if (!isfinite(exp) || exp < 0.0) exp = 0.0;
                [out addObject:apple_cookie_with_partition(@{
                  @"name" : c.name ?: @"",
                  @"domain" : dom,
                  @"path" : path,
                  @"hostOnly" : (![dom hasPrefix:@"."]) ? @YES : @NO,
                  @"secure" : c.isSecure ? @YES : @NO,
                  @"httpOnly" : c.isHTTPOnly ? @YES : @NO,
                  @"expires" : @(exp),
                  @"sameSite" : apple_cookie_same_site_str(c),
                }, c)];
              }
              apple_cookie_post_json(@{
                @"browser_cookies_get" : @{
                  @"id" : @(req_id),
                  @"ok" : @YES,
                  @"error" : @"",
                  @"cookies" : out,
                }
              });
              done();
            });
          });
        },
        ^{
          apple_cookie_post_json(@{
            @"browser_cookies_get" : @{
              @"id" : @(req_id),
              @"ok" : @YES,
              @"error" : @"",
              @"cookies" : @[],
            }
          });
        },
        ^(NSString *err) { apple_cookie_post_get_err(req_id, err); });
  });
  return req_id;
}

int32_t mb_host_browser_cookies_for_url_supported(void) { return 1; }

int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t part_s, int32_t persistent, moonbit_string_t url_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  NSString *url = mb_ns_from_string(url_s) ?: @"";
  BOOL is_https = NO;
  NSString *req_host = nil, *req_path = nil;
  if (!browser_partition_ok(partition) || !apple_cookie_parse_url(url, &is_https, &req_host, &req_path)) return 0;
  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);
  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    apple_cookie_read_store_async(
        partition, want_persistent, drop_gen, done,
        ^(WKWebsiteDataStore *store) {
          apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *cookies) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
                apple_cookie_post_for_url_err(req_id, @"partition dropped");
                done();
                return;
              }
              double now_sec = [NSDate date].timeIntervalSince1970;
              NSMutableArray *out = [NSMutableArray array];
              for (NSHTTPCookie *c in cookies) {
                if (!apple_cookie_matches_url(c, is_https, req_host, req_path, now_sec)) continue;
                NSString *dom = c.domain ?: @"";
                NSString *path = c.path.length ? c.path : @"/";
                double exp = c.expiresDate ? c.expiresDate.timeIntervalSince1970 : 0.0;
                if (!isfinite(exp) || exp < 0.0) exp = 0.0;
                NSString *ss = apple_cookie_same_site_str(c);
                // WKHTTPCookieStore normalizes unset sameSitePolicy (nil) to @"none" even for non-Secure
                // cookies; report non-Secure @"none" as @"unspecified" so callers can pass results straight
                // back to browser_set_cookies_async without tripping SameSite=None requires Secure.
                if (!c.isSecure && [ss isEqualToString:@"none"]) ss = @"unspecified";
                [out addObject:apple_cookie_with_partition(@{
                  @"name" : c.name ?: @"",
                  @"value" : c.value ?: @"",
                  @"domain" : dom,
                  @"path" : path,
                  @"hostOnly" : (![dom hasPrefix:@"."]) ? @YES : @NO,
                  @"secure" : c.isSecure ? @YES : @NO,
                  @"httpOnly" : c.isHTTPOnly ? @YES : @NO,
                  @"expires" : @(exp),
                  @"sameSite" : ss,
                }, c)];
              }
              apple_cookie_post_for_url_ok(req_id, out);
              done();
            });
          });
        },
        ^{ apple_cookie_post_for_url_ok(req_id, @[]); },
        ^(NSString *err) { apple_cookie_post_for_url_err(req_id, err); });
  });
  return req_id;
}

static void apple_cookie_post_delete_result(int32_t req_id, NSString *err, NSArray *items) {
  apple_cookie_post_json(@{
    @"browser_cookies_delete" : @{
      @"id" : @(req_id),
      @"ok" : err ? @NO : @YES,
      @"error" : err ?: @"",
      @"items" : err ? @[] : items,
    }
  });
}

// Delete cookies matching `keys` (apple_cookie_slot_key) from `store`, reading back after to report what was asked and
// what is still there. `stop` returning YES cancels without calling `then`.
static void apple_cookies_delete(WKWebsiteDataStore *store, NSArray<NSString *> *keys, BOOL (^stop)(void),
                                 void (^then)(NSSet<NSString *> *asked, NSSet<NSString *> *still_there)) {
  WKHTTPCookieStore *cs = store.httpCookieStore;
  NSSet<NSString *> *wanted = [NSSet setWithArray:keys];
  apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *cookies) {
    dispatch_async(dispatch_get_main_queue(), ^{
      if (stop && stop()) return;
      // (each as the store has it: a cookie made anew of its name, domain and path may lack what tells it)
      NSMutableArray<NSHTTPCookie *> *ask = [NSMutableArray array];
      NSMutableSet<NSString *> *asked = [NSMutableSet set];
      for (NSHTTPCookie *c in cookies) {
        NSString *key = apple_cookie_key_of(c);
        if ([wanted containsObject:key]) {
          [ask addObject:c];
          [asked addObject:key];
        }
      }
      dispatch_block_t read_back = ^{
        apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *left) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (stop && stop()) return;
            NSMutableSet<NSString *> *still_there = [NSMutableSet set];
            for (NSHTTPCookie *c in left) {
              NSString *key = apple_cookie_key_of(c);
              if ([wanted containsObject:key]) [still_there addObject:key];
            }
            then(asked, still_there);
          });
        });
      };
      __block NSUInteger left = ask.count;
      if (left == 0) read_back();
      for (NSHTTPCookie *c in ask) {
        [cs deleteCookie:c completionHandler:^{
          dispatch_async(dispatch_get_main_queue(), ^{
            if (--left == 0) read_back();
          });
        }];
      }
    });
  });
}

int32_t mb_host_browser_delete_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  NSData *data = [mb_ns_from_string(json_s) ?: @"" dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![parsed isKindOfClass:NSArray.class]) return 0;
  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);
  NSMutableArray<NSMutableDictionary *> *items = [NSMutableArray array];
  NSMutableArray<NSString *> *keys = [NSMutableArray array];
  for (id raw in (NSArray *)parsed) {
    NSDictionary *d = [raw isKindOfClass:NSDictionary.class] ? raw : @{};
    NSMutableDictionary *item = [@{@"i" : @(items.count), @"status" : @"not_found", @"error" : @""} mutableCopy];
    for (NSString *k in @[ @"name", @"domain", @"path" ]) item[k] = [d[k] isKindOfClass:NSString.class] ? d[k] : @"";
    if ([d[@"partitionKey"] isKindOfClass:NSDictionary.class]) item[@"partitionKey"] = d[@"partitionKey"];
    [items addObject:item];
    [keys addObject:apple_cookie_slot_key(item[@"domain"], item[@"path"], item[@"name"], apple_cookie_asked_partition(d))];
  }
  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    BOOL (^dropped)(void) = ^BOOL {
      if (browser_drop_gen_of(partition) == drop_gen && !(want_persistent && browser_being_deleted(partition))) return NO;
      apple_cookie_post_delete_result(req_id, @"partition dropped", nil);
      done();
      return YES;
    };
    apple_cookie_read_store_async(
        partition, want_persistent, drop_gen, done,
        ^(WKWebsiteDataStore *store) {
          apple_cookies_delete(store, keys, dropped, ^(NSSet<NSString *> *asked, NSSet<NSString *> *still_there) {
            for (NSUInteger i = 0; i < items.count; i++) {
              if ([still_there containsObject:keys[i]]) items[i][@"status"] = @"still_there";
              else if ([asked containsObject:keys[i]]) items[i][@"status"] = @"deleted";
            }
            apple_cookie_post_delete_result(req_id, nil, items);
            done();
          });
        },
        ^{ apple_cookie_post_delete_result(req_id, nil, items); },
        ^(NSString *err) { apple_cookie_post_delete_result(req_id, err ?: @"cookie store unavailable", nil); });
  });
  return req_id;
}

// `cookies` written in `store` (kept till then), then read back: WebKit calls back alike for one it kept and one it refused (over an HttpOnly
// cookie by one that is not, a partition key it has no word for), so what the store has now is what is told. `then` is
// given those not there as written, by their keys (apple_cookie_key_of), with why; nil where `stop` said so, once all
// were written. Of one cookie written twice the later counts.
static void apple_cookies_write(WKWebsiteDataStore *store, NSArray<NSHTTPCookie *> *cookies, BOOL (^stop)(void),
                                void (^then)(NSDictionary<NSString *, NSString *> *unkept)) {
  __block NSUInteger remaining = cookies.count;
  for (NSHTTPCookie *ck in cookies) {
    [store.httpCookieStore setCookie:ck completionHandler:^{
      dispatch_async(dispatch_get_main_queue(), ^{
        if (--remaining > 0) return;
        if (stop && stop()) {
          then(nil);
          return;
        }
        apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *now) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (stop && stop()) {
              then(nil);
              return;
            }
            NSMutableDictionary<NSString *, NSHTTPCookie *> *there = [NSMutableDictionary dictionary];
            for (NSHTTPCookie *c in now) there[apple_cookie_key_of(c)] = c;
            NSMutableDictionary<NSString *, NSHTTPCookie *> *last = [NSMutableDictionary dictionary];
            for (NSHTTPCookie *c in cookies) last[apple_cookie_key_of(c)] = c;
            NSMutableDictionary<NSString *, NSString *> *unkept = [NSMutableDictionary dictionary];
            for (NSString *key in last) {
              NSHTTPCookie *want = last[key], *has = there[key];
              BOOL ended = want.expiresDate && want.expiresDate.timeIntervalSinceNow <= 0;
              if (ended ? !has : has && [has.value isEqualToString:want.value]) continue;
              unkept[key] = ended ? @"still there after it was written as expired" : @"not in the store as written";
            }
            then(unkept);
          });
        });
      });
    }];
  }
}

int32_t mb_host_browser_set_cookies_async(moonbit_string_t part_s, int32_t persistent, int32_t skip_existing,
                                          moonbit_string_t json_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  NSString *json = mb_ns_from_string(json_s) ?: @"";
  NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![parsed isKindOfClass:NSArray.class]) return 0;
  NSArray *items = (NSArray *)parsed;

  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);

  NSUInteger count = items.count;
  NSMutableArray *results = [NSMutableArray arrayWithCapacity:count];
  NSMutableArray *to_write_idx = [NSMutableArray array];
  NSMutableArray<NSHTTPCookie *> *to_write_cookies = [NSMutableArray array];
  NSMutableArray<NSString *> *to_write_keys = [NSMutableArray array];
  int32_t initial_failed_cnt = 0;

  for (NSUInteger i = 0; i < count; i++) {
    id raw = items[i];
    if (![raw isKindOfClass:NSDictionary.class]) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @((int32_t)i),
        @"name" : @"",
        @"domain" : @"",
        @"path" : @"/",
        @"status" : @"failed",
        @"error" : @"cookie entry is not an object",
      } mutableCopy]];
      continue;
    }
    NSDictionary *d = (NSDictionary *)raw;
    int32_t idx = [d[@"i"] isKindOfClass:NSNumber.class] ? [d[@"i"] intValue] : (int32_t)i;
    NSString *name = [d[@"name"] isKindOfClass:NSString.class] ? (NSString *)d[@"name"] : @"";
    NSString *dom = [d[@"domain"] isKindOfClass:NSString.class] ? (NSString *)d[@"domain"] : @"";
    NSString *path = [d[@"path"] isKindOfClass:NSString.class] && ((NSString *)d[@"path"]).length ? (NSString *)d[@"path"] : @"/";
    id pre_err = d[@"err"];
    if ([pre_err isKindOfClass:NSString.class] && ((NSString *)pre_err).length > 0) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @(idx),
        @"name" : name,
        @"domain" : dom,
        @"path" : path,
        @"status" : @"failed",
        @"error" : (NSString *)pre_err,
      } mutableCopy]];
      continue;
    }
    NSString *cerr = nil;
    NSHTTPCookie *ck = apple_cookie_from_dict(d, &cerr);
    if (!ck) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @(idx),
        @"name" : name,
        @"domain" : dom,
        @"path" : path,
        @"status" : @"failed",
        @"error" : cerr ?: @"invalid cookie",
      } mutableCopy]];
      continue;
    }
    [results addObject:[@{
      @"i" : @(idx),
      @"name" : name,
      @"domain" : dom,
      @"path" : path,
      @"status" : @"written",
      @"error" : @"",
    } mutableCopy]];
    [to_write_idx addObject:@(i)];
    [to_write_cookies addObject:ck];
    [to_write_keys addObject:apple_cookie_slot_key(dom, path, name, apple_cookie_asked_partition(d))];
  }

  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    if (browser_drop_gen_of(partition) != drop_gen) {
      apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
      done();
      return;
    }
    NSString *open_err = nil;
    WKWebsiteDataStore *store = apple_cookie_open_store(partition, want_persistent, &open_err);
    if (!store) {
      apple_cookie_post_set_result(req_id, NO, open_err, 0, 0, 0, @[]);
      done();
      return;
    }
    void (^do_write)(NSSet<NSString *> *existing) = ^(NSSet<NSString *> *existing) {
      if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
        apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
        done();
        return;
      }
      NSMutableArray<NSHTTPCookie *> *pending_ck = [NSMutableArray array];
      int32_t skipped_cnt = 0;
      for (NSUInteger j = 0; j < to_write_cookies.count; j++) {
        NSUInteger pos = [to_write_idx[j] unsignedIntegerValue];
        if (existing && [existing containsObject:to_write_keys[j]]) {
          results[pos][@"status"] = @"skipped";
          skipped_cnt++;
        } else {
          [pending_ck addObject:to_write_cookies[j]];
        }
      }
      if (pending_ck.count == 0) {
        apple_cookie_post_set_result(req_id, YES, @"", 0, skipped_cnt, initial_failed_cnt, results);
        done();
        return;
      }
      apple_cookies_write(store, pending_ck, ^BOOL {
        return browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition));
      }, ^(NSDictionary<NSString *, NSString *> *unkept) {
        if (!unkept) {
          apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
          done();
          return;
        }
        int32_t written_cnt = (int32_t)pending_ck.count, unkept_cnt = 0;
        for (NSUInteger k = 0; k < to_write_cookies.count; k++) {
          NSMutableDictionary *item = results[[to_write_idx[k] unsignedIntegerValue]];
          NSString *why = unkept[apple_cookie_key_of(to_write_cookies[k])];
          if (!why || ![item[@"status"] isEqual:@"written"]) continue;
          item[@"status"] = @"failed";
          item[@"error"] = why;
          written_cnt--;
          unkept_cnt++;
        }
        apple_cookie_post_set_result(req_id, YES, @"", written_cnt, skipped_cnt, initial_failed_cnt + unkept_cnt, results);
        done();
      });
    };

    if (skip_existing != 0 && to_write_cookies.count > 0) {
      apple_cookies_all(store, ^(NSArray<NSHTTPCookie *> *existing_cookies) {
        dispatch_async(dispatch_get_main_queue(), ^{
          if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
            apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
            done();
            return;
          }
          NSMutableSet<NSString *> *keys = [NSMutableSet setWithCapacity:existing_cookies.count];
          for (NSHTTPCookie *c in existing_cookies) {
            [keys addObject:apple_cookie_key_of(c)];
          }
          do_write(keys);
        });
      });
    } else {
      do_write(nil);
    }
  });
  return req_id;
}
