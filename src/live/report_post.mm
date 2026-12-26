// SPDX-License-Identifier: GPL-3.0-or-later
// postJson for macOS.
#include "live/report.h"

#import <Foundation/Foundation.h>

namespace framaleon::live {

int postJson(const std::string& url, const std::string& body) {
    @autoreleasepool {
        NSURL* const address = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
        if (!address) return 0;
        NSMutableURLRequest* const request = [NSMutableURLRequest requestWithURL:address];
        request.HTTPMethod = @"POST";
        request.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        [request setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        [request setValue:@"Framaleon" forHTTPHeaderField:@"User-Agent"];
        // Keeps no cookies and no cache.
        NSURLSessionConfiguration* const settings = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        settings.timeoutIntervalForResource = 4;
        NSURLSession* const session = [NSURLSession sessionWithConfiguration:settings];
        const dispatch_semaphore_t answered = dispatch_semaphore_create(0);
        __block int status = 0;
        [[session dataTaskWithRequest:request
                    completionHandler:^(NSData*, NSURLResponse* response, NSError* error) {
                        if (!error && [response isKindOfClass:[NSHTTPURLResponse class]]) {
                            status = int([(NSHTTPURLResponse*)response statusCode]);
                        }
                        dispatch_semaphore_signal(answered);
                    }] resume];
        dispatch_semaphore_wait(answered, DISPATCH_TIME_FOREVER);
        [session finishTasksAndInvalidate];
        return status;
    }
}

} // namespace framaleon::live
