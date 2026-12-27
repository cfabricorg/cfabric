#import <Foundation/Foundation.h>
@interface Model : NSObject
@property(nonatomic, assign) int score;
@property(nonatomic, copy) NSString *name;
@property(nonatomic, readonly) int doubled;
@end
@implementation Model
- (int)doubled { return self.score * 2; }
@end
int main(void) {
    @autoreleasepool {
        Model *m = [Model new];
        m.score = 21;
        m.name = @"hello";
        int ok = m.doubled == 42 && m.name.length == 5 && [m score] == 21;
        [m release];
        return !ok;
    }
}
