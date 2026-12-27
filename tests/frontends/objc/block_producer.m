#import <Foundation/Foundation.h>
extern int testCapture(void *);
int main(void) {
    @autoreleasepool {
        int base = 40;
        NSString *s = @"hi";
        int (^add)(int) = ^(int x) { return base + x + [s length]; };
        return testCapture(add) != 43;
    }
}
