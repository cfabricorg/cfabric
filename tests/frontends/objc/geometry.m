#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        NSPoint p = {1.5, 2.5};
        NSRect r = {{3, 5}, {7, 9}};
        NSRange range = {3, 4};
        NSPoint a = [[NSValue valueWithPoint:p] pointValue];
        NSRect b = [[NSValue valueWithRect:r] rectValue];
        NSRange c = [[NSValue valueWithRange:range] rangeValue];
        return a.x != 1.5 || a.y != 2.5 || b.origin.y != 5 || b.size.width != 7 ||
               b.size.height != 9 || c.location != 3 || c.length != 4;
    }
}
