#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        int n = 20;
        NSDictionary *items = @{@"a": @(n+22), @"b": @3.5, @"c": @YES,};
        return [items count] != 3 || [[items objectForKey:@"a"] longValue] != 42 ||
               [[items objectForKey:@"b"] doubleValue] != 3.5 ||
               ![[items objectForKey:@"c"] boolValue] || [@{} count] != 0;
    }
}
