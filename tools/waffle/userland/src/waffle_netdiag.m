/*
 * Explicitly-invoked, standalone neutral connectivity probe for the port.
 * Never installed as a daemon or run automatically.
 * Usage: waffle_netdiag (--clock-only|--network) <host Unix UTC seconds>
 * --network requests only example.com over normal DNS and HTTPS, without
 * credentials, cookies, caches, redirects or altered TLS trust.
 */
#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <dispatch/dispatch.h>
#include <limits.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include "waffle_netdiag.h"

#define ND_HOST "example.com"
#define ND_URL @"https://example.com/"
#define ND_PATH_LIMIT_S 4
#define ND_DNS_LIMIT_S 12
#define ND_HTTPS_LIMIT_S 15

static void probe_path(nd_result *r)
{
    nw_path_monitor_t monitor = nw_path_monitor_create();
    if (!monitor) {
        r->path_status = ND_ERROR;
        return;
    }
    dispatch_queue_t q = dispatch_queue_create("waffle.netdiag.path", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block bool observed = false;
    __block nd_result result = {0};
    nw_path_monitor_set_queue(monitor, q);
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
        if (observed) return;
        observed = true;
        enum nd_status status;
        switch (nw_path_get_status(path)) {
        case nw_path_status_satisfied: status = ND_OK; break;
        case nw_path_status_unsatisfied: status = ND_UNSATISFIED; break;
        case nw_path_status_satisfiable: status = ND_REQUIRES_CONNECTION; break;
        default: status = ND_ERROR; break;
        }
        nd_set_path(&result, status,
            nw_path_uses_interface_type(path, nw_interface_type_cellular),
            nw_path_uses_interface_type(path, nw_interface_type_wifi),
            nw_path_has_ipv4(path), nw_path_has_ipv6(path));
        dispatch_semaphore_signal(done);
    });
    nw_path_monitor_start(monitor);
    bool timed_out = dispatch_semaphore_wait(done,
        dispatch_time(DISPATCH_TIME_NOW, ND_PATH_LIMIT_S * NSEC_PER_SEC)) != 0;
    nw_path_monitor_cancel(monitor);
    if (timed_out) {
        r->path_status = ND_TIMEOUT;
    } else {
        r->path_status = result.path_status;
        r->path_if = result.path_if;
        r->path_ip = result.path_ip;
    }
}

static void probe_dns(nd_result *r)
{
    dispatch_queue_t q = dispatch_queue_create("waffle.netdiag.dns", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block nd_result dns = {0};
    dispatch_async(q, ^{
        struct addrinfo hints = {0};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *addresses = NULL;
        int code = getaddrinfo(ND_HOST, "443", &hints, &addresses);
        bool v4 = false, v6 = false;
        if (code == 0) {
            for (struct addrinfo *it = addresses; it; it = it->ai_next) {
                v4 |= it->ai_family == AF_INET;
                v6 |= it->ai_family == AF_INET6;
            }
        }
        if (addresses) freeaddrinfo(addresses);
        nd_set_dns(&dns, code, v4, v6);
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done,
        dispatch_time(DISPATCH_TIME_NOW, ND_DNS_LIMIT_S * NSEC_PER_SEC)) != 0) {
        r->dns_status = ND_TIMEOUT;
        return;
    }
    r->dns_status = dns.dns_status;
    r->dns_code = dns.dns_code;
    r->ipv4 = dns.ipv4;
    r->ipv6 = dns.ipv6;
}

@interface NDHTTPSDelegate : NSObject <NSURLSessionTaskDelegate> {
    nd_metrics _metrics;
    dispatch_semaphore_t _metricsDone;
}
- (BOOL)readMetrics:(nd_metrics *)result deadline:(dispatch_time_t)deadline;
@end

static enum nd_proto protocol_kind(NSString *name)
{
    if (!name || name.length == 0) return ND_PROTO_UNKNOWN;
    if ([name isEqualToString:@"http/1.0"] || [name isEqualToString:@"http/1.1"]) return ND_PROTO_HTTP1;
    if ([name isEqualToString:@"h2"]) return ND_PROTO_H2;
    if ([name isEqualToString:@"h3"]) return ND_PROTO_H3;
    return ND_PROTO_OTHER;
}

@implementation NDHTTPSDelegate
- (instancetype)init
{
    self = [super init];
    if (self) _metricsDone = dispatch_semaphore_create(0);
    return self;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics
{
    (void)session; (void)task;
    NSArray<NSURLSessionTaskTransactionMetrics *> *items = metrics.transactionMetrics;
    if (items.count != 1) {
        _metrics = nd_metrics_classify(items.count, ND_FETCH_UNKNOWN, ND_PROTO_UNKNOWN,
            false, false, false, false, false);
    } else {
        NSURLSessionTaskTransactionMetrics *item = items.firstObject;
        enum nd_fetch fetch = ND_FETCH_UNKNOWN;
        switch (item.resourceFetchType) {
        case NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad: fetch = ND_FETCH_NETWORK; break;
        case NSURLSessionTaskMetricsResourceFetchTypeLocalCache: fetch = ND_FETCH_CACHE; break;
        /* Server push is no longer supported on iOS 17+/aligned SDKs. */
        default: break;
        }
        /* Retain only fixed enums and presence flags, never raw URLs, dates,
         * IPs, headers, certificates or request/session data. */
        _metrics = nd_metrics_classify(1, fetch, protocol_kind(item.networkProtocolName),
            [item isReusedConnection], item.secureConnectionStartDate != nil,
            item.secureConnectionEndDate != nil, [item isProxyConnection],
            [item isCellular]);
    }
    dispatch_semaphore_signal(_metricsDone);
}
- (BOOL)readMetrics:(nd_metrics *)result deadline:(dispatch_time_t)deadline
{
    if (dispatch_semaphore_wait(_metricsDone, deadline) != 0) return NO;
    *result = _metrics;
    return YES;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 willPerformHTTPRedirection:(NSHTTPURLResponse *)response
 newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler
{
    (void)session; (void)task; (void)response; (void)request;
    completionHandler(nil);
}
- (void)URLSession:(NSURLSession *)session
 didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler
{
    (void)session;
    /* Leave the public CA and hostname validation entirely to Foundation. */
    if ([challenge.protectionSpace.authenticationMethod
         isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    } else {
        completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
    }
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler
{
    (void)task;
    [self URLSession:session didReceiveChallenge:challenge completionHandler:completionHandler];
}
@end

static void probe_https(nd_result *r)
{
    NSURLSessionConfiguration *config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    config.HTTPCookieStorage = nil;
    config.HTTPShouldSetCookies = NO;
    config.URLCredentialStorage = nil;
    config.URLCache = nil;
    config.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    config.timeoutIntervalForRequest = 10;
    config.timeoutIntervalForResource = ND_HTTPS_LIMIT_S - 1;
    config.waitsForConnectivity = NO;
    NDHTTPSDelegate *delegate = [[NDHTTPSDelegate alloc] init];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:delegate delegateQueue:nil];
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:ND_URL]];
    request.HTTPMethod = @"HEAD";
    request.HTTPShouldHandleCookies = NO;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block nd_result https = {0};
    NSURLSessionDataTask *task = [session dataTaskWithRequest:request
        completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            (void)data; /* no response content or headers are retained */
            int status = 0;
            if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                NSInteger code = ((NSHTTPURLResponse *)response).statusCode;
                if (code >= 100 && code <= 599) status = (int)code;
            }
            bool url_error = error && [error.domain isEqualToString:NSURLErrorDomain] &&
                error.code >= INT_MIN && error.code <= INT_MAX;
            nd_set_https(&https, status, error != nil, url_error,
                url_error ? (int)error.code : 0);
            dispatch_semaphore_signal(done);
        }];
    r->metrics.status = ND_METRIC_UNAVAILABLE;
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, ND_HTTPS_LIMIT_S * NSEC_PER_SEC);
    [task resume];
    if (dispatch_semaphore_wait(done, deadline) != 0) {
        [session invalidateAndCancel];
        r->https_status = ND_TIMEOUT;
        return;
    }
    [session finishTasksAndInvalidate];
    r->https_status = https.https_status;
    r->http_status = https.http_status;
    r->https_url_error = https.https_url_error;
    r->https_other_error = https.https_other_error;
    /* A callback may arrive after completion. Its absence is explicit and bounded.
     * The completion and metrics semaphores publish independent result structs. */
    (void)[delegate readMetrics:&r->metrics deadline:deadline];
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        int64_t ref;
        bool network = false;
        if (argc != 3 || !nd_parse_mode(argv[1], &network) ||
            !nd_parse_ref(argv[2], &ref)) {
            fprintf(stderr, "usage: waffle_netdiag (--clock-only|--network) <host Unix UTC seconds>\n");
            return 2;
        }
        nd_result result = {0};
        nd_set_clock(&result, (int64_t)time(NULL), ref);
        if (network) {
            probe_path(&result);
            probe_dns(&result);
            /* The system HTTP path may resolve independently of libc DNS. */
            probe_https(&result);
        }
        char buffer[512];
        int n = nd_format(&result, network, buffer, sizeof(buffer));
        if (n < 0 || (size_t)n >= sizeof(buffer)) return 2;
        puts(buffer);
        return nd_exit(&result, network);
    }
}
