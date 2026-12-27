#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        NSMutableDictionary *d = [NSMutableDictionary dictionary];
        NSMutableArray *a = [NSMutableArray array];
        [a addObject:@1];
        a[0] = @42;
        d[@"values"] = a;
        return [d[@"values"][0] longValue] != 42 || d[@"other"] != nil;
    }
}
