// SPDX-License-Identifier: GPL-3.0-or-later
// For macOS.
#include "live/http.h"

#import <Foundation/Foundation.h>

// Passes on what comes, on a thread of the session.
@interface FramaleonReader : NSObject <NSURLSessionDataDelegate> {
@public
    const std::function<bool(std::string_view)>* part;
    dispatch_semaphore_t ended;
    bool whole;
}
@end

@implementation FramaleonReader
- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)task
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))decide {
    const bool found = [response isKindOfClass:[NSHTTPURLResponse class]] && [(NSHTTPURLResponse*)response statusCode] == 200;
    decide(found ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data {
    [data enumerateByteRangesUsingBlock:^(const void* bytes, NSRange range, BOOL* stop) {
        if ((*self->part)({static_cast<const char*>(bytes), range.length})) return;
        *stop = YES;
        [task cancel];
    }];
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    whole = error == nil;
    dispatch_semaphore_signal(ended);
}
@end

namespace framaleon::live {

namespace {

// Keeps no cookies and no cache.
NSURLSessionConfiguration* settingsFor(double seconds) {
    NSURLSessionConfiguration* const settings = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    settings.timeoutIntervalForResource = seconds;
    settings.HTTPAdditionalHeaders = @{@"User-Agent" : @"Framaleon"};
    return settings;
}

// The status, or 0 without an answer.
int ask(NSURLRequest* request, double seconds) {
    NSURLSession* const session = [NSURLSession sessionWithConfiguration:settingsFor(seconds)];
    const dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block int status = 0;
    [[session dataTaskWithRequest:request
                completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                    if (!error && [response isKindOfClass:[NSHTTPURLResponse class]]) {
                        status = int([(NSHTTPURLResponse*)response statusCode]);
                    }
                    dispatch_semaphore_signal(answered);
                }] resume];
    dispatch_semaphore_wait(answered, DISPATCH_TIME_FOREVER);
    [session finishTasksAndInvalidate];
    return status;
}

NSMutableURLRequest* requestTo(const std::string& url) {
    NSURL* const address = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
    return address ? [NSMutableURLRequest requestWithURL:address] : nil;
}

} // namespace

int postJson(const std::string& url, const std::string& body) {
    @autoreleasepool {
        NSMutableURLRequest* const request = requestTo(url);
        if (!request) return 0;
        request.HTTPMethod = @"POST";
        request.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        [request setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        return ask(request, 4);
    }
}

bool readUrl(const std::string& url, int seconds, const std::atomic<bool>& stop, const std::function<bool(std::string_view)>& part) {
    @autoreleasepool {
        NSMutableURLRequest* const request = requestTo(url);
        if (!request) return false;
        FramaleonReader* const reader = [[FramaleonReader alloc] init];
        reader->part = &part;
        reader->ended = dispatch_semaphore_create(0);
        NSURLSessionConfiguration* const settings = settingsFor(seconds);
        settings.timeoutIntervalForRequest = 10;   // without any data
        NSURLSession* const session = [NSURLSession sessionWithConfiguration:settings delegate:reader delegateQueue:nil];
        [[session dataTaskWithRequest:request] resume];
        while (dispatch_semaphore_wait(reader->ended, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
            if (!stop) continue;
            [session invalidateAndCancel];
            dispatch_semaphore_wait(reader->ended, DISPATCH_TIME_FOREVER);   // a canceled task still ends
            return false;
        }
        [session finishTasksAndInvalidate];   // it holds the reader until then
        return reader->whole;
    }
}

} // namespace framaleon::live
