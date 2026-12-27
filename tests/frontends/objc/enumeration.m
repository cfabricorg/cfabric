#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        NSMutableArray *values = [NSMutableArray array];
        for (int i = 0; i < 40; i++) [values addObject:@(i)];
        long sum = 0;
        for (NSNumber *v in values) {
            if ([v longValue] == 1) continue;
            if ([v longValue] == 38) break;
            sum += [v longValue];
        }
        for (id key in @{@"a": @1}) sum += [key length];
        return sum != 703;
    }
}
