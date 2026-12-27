#!/bin/sh
set -eu
cf=${CFABRIC:-./cfabric}
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
if [ "$(uname)" = Linux ]; then
    # The Linux job has no Apple SDK, linker or runtime. Inspect executable
    # headers and dyld install names here, then exercise the code on Darwin.
    for arch in arm64 x86_64; do
        case "$arch" in
            arm64) cpu=0c000001 ;;
            x86_64) cpu=07000001 ;;
        esac
        for probe in properties cocoa arc; do
            out="$dir/$arch-$probe"
            set --
            if [ "$probe" = arc ]; then set -- -fobjc-arc; fi
            "$cf" "$@" --target="$arch-macos" --objc-compiler=cfabric --linker=cfabric \
                -o "$out" "tests/frontends/objc/$probe.m"
            [ "$(od -An -tx1 -N8 "$out" | tr -d '[:space:]')" = "cffaedfe$cpu" ]
            grep -aq '/usr/lib/libobjc.A.dylib' "$out"
            grep -aq 'Foundation.framework' "$out"
        done
        grep -aq 'AppKit.framework' "$dir/$arch-cocoa"
        grep -aq 'WebKit.framework' "$dir/$arch-cocoa"
    done
    exit 0
fi
[ "$(uname)" = Darwin ] || exit 0

cat > "$dir/main.swift" <<'SWIFT'
@_extern(c) func countChars(_ n: Int) -> Int
print(countChars(12345))
SWIFT
cat > "$dir/bridge.m" <<'OBJC'
#import <Foundation/Foundation.h>
extern long offset(void);
long countChars(long n) {
    @autoreleasepool {
        return [[NSString stringWithFormat:@"%ld", n] length] + offset();
    }
}
OBJC
echo 'long offset(void) { return 7; }' > "$dir/offset.c"
"$cf" -o "$dir/app" "$dir/main.swift" "$dir/bridge.m" "$dir/offset.c"
[ "$("$dir/app")" = 12 ]
"$cf" -c "$dir/bridge.m" -o "$dir/bridge.o"
"$cf" -o "$dir/app" "$dir/main.swift" "$dir/bridge.o" "$dir/offset.c" -framework Foundation -lobjc
[ "$("$dir/app")" = 12 ]
cat > "$dir/main.m" <<'OBJC'
#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool { return [@"Hello" length] != EXPECTED; }
}
OBJC
"$cf" -DEXPECTED=5 "$dir/main.m"
"$cf" --lang=objc -DEXPECTED=5 --emit-only "$dir/main.m"
echo 'disp(42);' > "$dir/script.m"
[ "$("$cf" "$dir/script.m")" = 42 ]
[ "$("$cf" --lang=matlab "$dir/script.m")" = 42 ]
cat > "$dir/native.m" <<'OBJC'
#import <Foundation/Foundation.h>
#include <stdio.h>
int main(void) {
    NSString *s = [NSString stringWithUTF8String:"Hello"];
    SEL sel = @selector(length);
    printf("%lu %s %ld %.2f\n", [s length], [[s stringByAppendingString:@"!"] UTF8String],
           [[NSNumber numberWithLong:42] longValue], [[NSNumber numberWithDouble:3.25] doubleValue]);
    return sel != @selector(length);
}
OBJC
[ "$("$cf" --objc-compiler=cfabric "$dir/native.m")" = '5 Hello! 42 3.25' ]
"$cf" --objc-compiler=cfabric -c "$dir/native.m" -o "$dir/native.o"
nm -u "$dir/native.o" | grep -q '_objc_msgSend'
cat > "$dir/keywords.m" <<'OBJC'
#import <Foundation/Foundation.h>
#include <stdio.h>
int main(void) {
    @autoreleasepool {
        NSString *s = [[NSString alloc] initWithBytes:"a.b" length:3 encoding:NSUTF8StringEncoding];
        NSString *r = [s stringByReplacingOccurrencesOfString:@"." withString:@"é"];
        printf("%s %lu\n", [[r uppercaseString] UTF8String], [r lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
        [s release];
        return @selector(initWithBytes:length:encoding:) != @selector(initWithBytes:length:encoding:);
    }
}
OBJC
[ "$("$cf" --objc-compiler=cfabric "$dir/keywords.m")" = 'AÉB 4' ]
echo 'int main(void) { return [@"x" mystery]; }' > "$dir/bad.m"
if "$cf" --objc-compiler=cfabric -c "$dir/bad.m" -o "$dir/bad.o" 2>"$dir/error"; then exit 1; fi
grep -q 'unsupported Objective-C selector' "$dir/error"
cat > "$dir/pool.m" <<'OBJC'
#import <Foundation/Foundation.h>
long countChars(long n) {
    @autoreleasepool {
        for (int i = 0; i < 10; i++) {
            @autoreleasepool {
                if (i < 2) continue;
                if (i == 2) break;
            }
        }
        if (n) return [@"hello" length];
    }
    return 0;
}
OBJC
"$cf" --objc-compiler=cfabric -o "$dir/pool" "$dir/main.swift" "$dir/pool.m"
[ "$("$dir/pool")" = 5 ]
"$cf" --objc-compiler=cfabric -DEXPECTED=5 "$dir/main.m"
"$cf" --lang=objc --objc-compiler=cfabric -e 'int main(void) { @autoreleasepool { return [@"abc" length] != 3; } }'
cat > "$dir/string.swift" <<'SWIFT'
import Foundation
let s = NSString(string: "A😀é")
print(s.length)
print(NSString(string: "").length)
print(s as String)
print(s.uppercased)
print(s.lowercased)
print(s.appending("!"))
print(s.replacingOccurrences(of: "😀", with: "."))
SWIFT
expected=$(printf '4\n0\nA😀é\nA😀É\na😀é\nA😀é!\nA.é')
[ "$("$cf" "$dir/string.swift")" = "$expected" ]
"$cf" -o "$dir/string" "$dir/string.swift"
[ "$("$dir/string")" = "$expected" ]
echo '@_extern(c) func countChars(_ n: Int) -> Int' > "$dir/api.swift"
echo 'print(countChars(12345))' > "$dir/use.swift"
"$cf" --jobs=2 -o "$dir/group" "$dir/api.swift" "$dir/bridge.m" "$dir/use.swift" "$dir/offset.c"
[ "$("$dir/group")" = 12 ]
"$cf" -o "$dir/group" "$dir/api.swift" "$dir/use.swift" "$dir/bridge.o" "$dir/offset.c"
[ "$("$dir/group")" = 12 ]
"$cf" -DEXPECTED=5 "$dir/main.m" -o "$dir/trailing"
"$dir/trailing"
for compiler in clang cfabric; do
    "$cf" --objc-compiler="$compiler" -o "$dir/example" examples/objc/main.swift \
        examples/objc/bridge.m examples/objc/adjust.c
    [ "$("$dir/example")" = "$(printf '4\n5')" ]
done
cat > "$dir/values.swift" <<'EOF'
import Foundation
@_extern(c) func swap(_ text: NSString, _ n: Int, _ replacement: NSString) -> NSString
@_extern(c) func sizeOfText(_ text: NSString) -> Int
let a = "A.é" as NSString
let b = swap(a, 1, NSString(string: "😀"))
print(b.length)
print(sizeOfText(b))
print(b as String)
print(swap(a, 0, b).length)
EOF
cat > "$dir/values.m" <<'EOF'
#import <Foundation/Foundation.h>
NSString *swap(NSString *text, long n, NSString *replacement) {
    if (!n) return text;
    return [text stringByReplacingOccurrencesOfString:@"." withString:replacement];
}
long sizeOfText(NSString *text) {
    return [text lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}
EOF
for compiler in clang cfabric; do
    "$cf" --objc-compiler="$compiler" -o "$dir/values" "$dir/values.swift" "$dir/values.m"
    [ "$("$dir/values")" = "$(printf '4\n7\nA😀é\n3')" ]
done


cat > "$dir/interface.m" <<'OBJC'
#import <Foundation/Foundation.h>
@interface NSProcessInfo : NSObject
+ (NSProcessInfo *)processInfo;
- (int)processIdentifier;
@end
int main(void) {
    @autoreleasepool { return [[NSProcessInfo processInfo] processIdentifier] <= 0; }
}
OBJC
"$cf" --objc-compiler=cfabric "$dir/interface.m"
"$cf" --objc-compiler=cfabric -o "$dir/interface" "$dir/interface.m"
"$dir/interface"
echo '@interface Bad - (double)length; @end' > "$dir/bad.m"
if "$cf" --objc-compiler=cfabric -c "$dir/bad.m" -o "$dir/bad.o" 2>"$dir/error"; then exit 1; fi


cat > "$dir/blocks.m" <<'OBJC'
#import <Foundation/Foundation.h>
static int total;
int main(void) {
    void (^a)(void) = ^{ total++; };
    void (^b)(void) = ^{ total += 10; };
    b(); a(); b();
    return total != 21;
}
OBJC
"$cf" --objc-compiler=cfabric "$dir/blocks.m"
"$cf" --objc-compiler=cfabric -o "$dir/blocks" "$dir/blocks.m"
"$dir/blocks"
echo 'int main(void) { void (^a)(void) = ^{}; id obj = a; }' > "$dir/bad.m"
if "$cf" --objc-compiler=cfabric -c "$dir/bad.m" -o "$dir/bad.o" 2>"$dir/error"; then exit 1; fi


cat > "$dir/array.m" <<'OBJC'
#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool {
        NSArray *items = @[@[], @[@"a", @"bb"],];
        return [[items objectAtIndex:0] count] || [[items objectAtIndex:1] count] != 2;
    }
}
OBJC
"$cf" --objc-compiler=cfabric "$dir/array.m"
"$cf" --objc-compiler=cfabric -o "$dir/array" "$dir/array.m"
"$dir/array"
echo 'int main(void) { id items = @[42]; }' > "$dir/bad.m"
if "$cf" --objc-compiler=cfabric -c "$dir/bad.m" -o "$dir/bad.o" 2>"$dir/error"; then exit 1; fi


cat > "$dir/variadic.m" <<'OBJC'
#import <Foundation/Foundation.h>
@interface Formatter
- (id)format:(id)text, ...;
@end
int main(void) {
    @autoreleasepool {
        Formatter *f = nil;
        if ([f format:@"test", 42]) return 1;
        return [[NSString stringWithFormat:@"%d-%@", 123, @"ab"] length] != 6;
    }
}
OBJC
"$cf" --objc-compiler=cfabric "$dir/variadic.m"
"$cf" --objc-compiler=cfabric -o "$dir/variadic" "$dir/variadic.m"
"$dir/variadic"
echo 'int main(void) { return [@"x" substringFromIndex:0, 1] != nil; }' > "$dir/bad.m"
if "$cf" --objc-compiler=cfabric -c "$dir/bad.m" -o "$dir/bad.o" 2>"$dir/error"; then exit 1; fi

"$cf" --objc-compiler=cfabric tests/frontends/objc/class.m
"$cf" --objc-compiler=cfabric -o "$dir/class" tests/frontends/objc/class.m
"$dir/class"

"$cf" --objc-compiler=cfabric tests/frontends/objc/inherit.m
"$cf" --objc-compiler=cfabric -o "$dir/inherit" tests/frontends/objc/inherit.m
"$dir/inherit"

"$cf" --objc-compiler=cfabric tests/frontends/objc/ivars.m
"$cf" --objc-compiler=cfabric -o "$dir/ivars" tests/frontends/objc/ivars.m
"$dir/ivars"

"$cf" --objc-compiler=cfabric tests/frontends/objc/properties.m
"$cf" --objc-compiler=cfabric -o "$dir/properties" tests/frontends/objc/properties.m
"$dir/properties"

"$cf" --objc-compiler=cfabric tests/frontends/objc/protocols.m
"$cf" --objc-compiler=cfabric -o "$dir/protocols" tests/frontends/objc/protocols.m
"$dir/protocols"

"$cf" --objc-compiler=cfabric tests/frontends/objc/boxing.m
"$cf" --objc-compiler=cfabric -o "$dir/boxing" tests/frontends/objc/boxing.m
"$dir/boxing"

"$cf" --objc-compiler=cfabric tests/frontends/objc/subscripts.m
"$cf" --objc-compiler=cfabric -o "$dir/subscripts" tests/frontends/objc/subscripts.m
"$dir/subscripts"

"$cf" --objc-compiler=cfabric tests/frontends/objc/enumeration.m
"$cf" --objc-compiler=cfabric -o "$dir/enumeration" tests/frontends/objc/enumeration.m
"$dir/enumeration"

"$cf" --objc-compiler=cfabric tests/frontends/objc/geometry.m
"$cf" --objc-compiler=cfabric -o "$dir/geometry" tests/frontends/objc/geometry.m
"$dir/geometry"

# A separate compiler must be able to copy and invoke the stack block.
clang -fobjc-arc -c tests/frontends/objc/block_consumer.m -o "$dir/block_consumer.o"
"$cf" --objc-compiler=cfabric -o "$dir/block_test" tests/frontends/objc/block_producer.m "$dir/block_consumer.o"
"$dir/block_test"

"$cf" --objc-compiler=cfabric tests/frontends/objc/captures.m
"$cf" --objc-compiler=cfabric -o "$dir/captures" tests/frontends/objc/captures.m
"$dir/captures"

echo 'int main(void) { id x = nil; [x release]; return 0; }' > "$dir/manual.m"
if "$cf" --objc-compiler=cfabric -fobjc-arc -o "$dir/manual" "$dir/manual.m" 2>"$dir/err"; then
    echo "expected ARC to reject explicit release" >&2
    exit 1
fi
grep -q 'forbidden under ARC' "$dir/err"

for compiler in clang cfabric; do
    "$cf" --objc-compiler="$compiler" -fobjc-arc tests/frontends/objc/arc.m
    "$cf" --objc-compiler="$compiler" -fobjc-arc -o "$dir/arc" tests/frontends/objc/arc.m
    "$dir/arc"
done

# No system linker or SDK required. Exercise the host executable and inspect
# the other architecture without requiring Rosetta.
for arch in arm64 x86_64; do
    "$cf" --objc-compiler=cfabric --linker=cfabric --target="$arch-macos" \
        -o "$dir/$arch" tests/frontends/objc/properties.m
    otool -L "$dir/$arch" | grep -q '/usr/lib/libobjc.A.dylib'
    otool -L "$dir/$arch" | grep -q 'Foundation.framework'
    if [ "$arch" = "$(uname -m)" ]; then "$dir/$arch"; fi
done

"$cf" --objc-compiler=cfabric --linker=cfabric -o "$dir/cocoa" tests/frontends/objc/cocoa.m
"$dir/cocoa"

"$cf" --objc-compiler=cfabric tests/frontends/objc/types.m
"$cf" --objc-compiler=cfabric -o "$dir/types" tests/frontends/objc/types.m
"$dir/types"

"$cf" --objc-compiler=cfabric tests/frontends/objc/completion.m
"$cf" --objc-compiler=cfabric -o "$dir/completion" tests/frontends/objc/completion.m
"$dir/completion"

"$cf" --objc-compiler=cfabric tests/frontends/objc/compound.m
"$cf" --objc-compiler=cfabric -o "$dir/compound" tests/frontends/objc/compound.m
"$dir/compound"

"$cf" --objc-compiler=cfabric --linker=cfabric -o "$dir/copyproto" tests/frontends/objc/copyproto.m
"$dir/copyproto"
"$cf" --objc-compiler=cfabric tests/frontends/objc/copyproto.m

"$cf" --objc-compiler=cfabric tests/frontends/objc/synthesis.m
"$cf" --objc-compiler=cfabric -o "$dir/synthesis" tests/frontends/objc/synthesis.m
"$dir/synthesis"

# Invalid external protocol names must never reach class_addProtocol as nil.
"$cf" --objc-compiler=cfabric -o "$dir/missing" tests/frontends/objc/missing.m
status=0
"$dir/missing" >"$dir/missing.log" || status=$?
[ "$status" = 1 ]
grep -q 'cannot adopt protocol MissingProtocol in Broken' "$dir/missing.log"
