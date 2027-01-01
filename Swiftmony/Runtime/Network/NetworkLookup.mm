#import <Foundation/Foundation.h>
#include "Ethernet.hpp"
#include <arpa/inet.h>

// Some DNS configurations map every name to a synthetic benchmark address.
// Never connect to that range. Query the public resolver over TLS and send
// its IPv4 replies through the same route filter as system DNS answers.
@interface SMResolverDelegate : NSObject <NSURLSessionTaskDelegate>
@end
@implementation SMResolverDelegate
- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *))completionHandler {
    completionHandler(nil);
}
@end

void lookupPublicA(const std::string &name, void (^complete)(int, const std::vector<Ethernet::IP> &)) {
    @autoreleasepool {
        static NSURLSession *session = [] {
            auto *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
            config.HTTPCookieStorage = nil;
            config.URLCredentialStorage = nil;
            config.URLCache = nil;
            config.timeoutIntervalForResource = 6;
            return [NSURLSession sessionWithConfiguration:config
                                                 delegate:[SMResolverDelegate new]
                                            delegateQueue:nil];
        }();
        // The guest DNS parser accepts only ASCII letters, digits, hyphens and dots.
        NSString *url = [NSString stringWithFormat:@"https://1.1.1.1/dns-query?name=%s&type=A", name.c_str()];
        auto *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:url]];
        [request setValue:@"application/dns-json" forHTTPHeaderField:@"Accept"];
        [[session
            dataTaskWithRequest:request
              completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                std::vector<Ethernet::IP> records;
                int code = 2; // SERVFAIL
                if (!error && [(NSHTTPURLResponse *)response statusCode] == 200 && data.length) {
                    NSDictionary *payload = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
                    if ([payload isKindOfClass:NSDictionary.class] &&
                        [payload[@"Status"] isKindOfClass:NSNumber.class]) {
                        code = [payload[@"Status"] intValue];
                        NSArray *answers = payload[@"Answer"];
                        if (!code && [answers isKindOfClass:NSArray.class])
                            for (NSDictionary *entry in answers) {
                                if ([entry[@"type"] intValue] != 1)
                                    continue;
                                Ethernet::IP address;
                                if (inet_pton(AF_INET, [entry[@"data"] UTF8String], address.data()) == 1)
                                    records.push_back(address);
                            }
                    }
                }
                complete(code, records);
              }] resume];
    }
}
