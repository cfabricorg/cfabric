#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        int base = 40;
        NSString *s = @"hi";
        int (^add)(int) = ^(int x) { return base + x + [s length]; };
        base = 0;
        if (add(0) != 42) return 1;
        return add(1) != 43;
    }
}
