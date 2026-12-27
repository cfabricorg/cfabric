#import <Foundation/Foundation.h>
int testCapture(void *opaque) {
    int (^block)(int) = (__bridge int (^)(int))opaque;
    return block(1);
}
