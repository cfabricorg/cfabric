#import <Foundation/Foundation.h>

extern long adjust(long value);

long decimalLength(long value) {
    @autoreleasepool {
        NSNumber *number = [NSNumber numberWithLong:adjust(value)];
        return [[number description] length];
    }
}
