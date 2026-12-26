#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSString *s = [@"Hello" stringByAppendingString:@", CFabric!"];
        puts([s UTF8String]);
    }
    return 0;
}
